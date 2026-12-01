//! A Rust client and a C++ service.
//!
//! `fixtures/pql_cpp_schema.bin` is the schema the C++ library publishes for
//! its model of the tokens query service (cpp/tests/graphql_pql_fixture.hpp:
//! the same types and rows as `graphql_rtokens.rs`). This test compiles the
//! query texts against it — the requests are `pql_cpp_requests.tsv`, which
//! the C++ test answers — and reads the answers the C++ service gave
//! (`pql_cpp_answers.tsv`): each must be the GraphQL response the Rust
//! service gives for the same query (`pql_rust_rtokens.json`).

use psio::graphql::service::{request, Published};
use psio::graphql::{Query, Variables};
use psio::json::TextForm;
use psio::pssz::dynamic::CustomHandlers;
use psio::{PsszPack, PsszUnpack, ToPsszSchema};

#[derive(Clone, Copy, Debug, PartialEq, Eq, PsszPack, PsszUnpack, ToPsszSchema)]
#[psio(transparent, custom = "AccountNumber")]
struct AccountNumber {
    value: u64,
}
impl TextForm for AccountNumber {
    fn to_text(&self, out: &mut String) {
        out.push_str(&psio::compress_name::number_to_name(self.value));
    }
    fn from_text(text: &str) -> Option<Self> {
        match psio::compress_name::name_to_number(text) {
            0 => None,
            value => Some(Self { value }),
        }
    }
}
psio::json_text_form!(AccountNumber);

#[derive(serde::Deserialize)]
struct Recorded {
    name: String,
    text: String,
    response: String,
}

fn fixture(name: &str) -> String {
    format!("{}/tests/fixtures/{name}", env!("CARGO_MANIFEST_DIR"))
}
fn unhex(text: &str) -> Vec<u8> {
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).expect("hex")).collect()
}
fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

#[test]
fn a_rust_client_queries_the_cpp_service() {
    let published = Published::from_bytes(&std::fs::read(fixture("pql_cpp_schema.bin")).unwrap()).unwrap();
    let mut handlers = CustomHandlers::new();
    handlers.add_type::<AccountNumber>().unwrap();
    let recorded: Vec<Recorded> =
        serde_json::from_str(&std::fs::read_to_string(fixture("pql_rust_rtokens.json")).unwrap()).unwrap();

    // The requests this client sends.
    let queries: Vec<Query> = recorded
        .iter()
        .map(|case| {
            Query::new(&published.schema, &case.text, None, &Variables::new(), Some(&handlers))
                .unwrap_or_else(|e| panic!("{}: {e}", case.name))
        })
        .collect();
    let requests: String =
        recorded.iter().zip(&queries).map(|(case, query)| format!("{}\t{}\n", case.name, hex(&request(query)))).collect();
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(fixture("pql_cpp_requests.tsv"), &requests).unwrap();
    }
    assert_eq!(std::fs::read_to_string(fixture("pql_cpp_requests.tsv")).expect("the requests fixture"), requests);

    // The answers the C++ service gave to them.
    let answers = std::fs::read_to_string(fixture("pql_cpp_answers.tsv")).expect("the answers the C++ test records");
    let answers: Vec<(&str, Vec<u8>)> =
        answers.lines().map(|line| line.split_once('\t').unwrap()).map(|(name, hex)| (name, unhex(hex))).collect();
    assert_eq!(answers.len(), recorded.len());
    for ((case, query), (name, answer)) in recorded.iter().zip(&queries).zip(&answers) {
        assert_eq!(*name, case.name);
        let response = query
            .response_json(&published.schema, Some(&handlers), answer)
            .unwrap_or_else(|e| panic!("{}: {e}", case.name));
        assert_eq!(response, case.response, "{}", case.name);
    }
}

// ── The C++ library's own GraphQL fixtures ──────────────────────────────────
//
// For each model: the schema the C++ library publishes
// (`pql_cpp_<model>_schema.bin`), queries generated from it here
// (`pql_cpp_<model>_cases.tsv`: the text and the request), and what the C++
// test recorded for each (`pql_cpp_<model>_results.tsv`): the pql answer and
// the response of the C++ *text* engine for the same text. Reading the
// answer must give that response.

use psio::graphql::{FieldType, GqlSchema};

fn selection(schema: &GqlSchema, ty: &FieldType, next: &mut dyn FnMut(usize) -> usize, alias: &mut u32, depth: u32) -> Option<String> {
    match ty {
        FieldType::Leaf { .. } => Some(String::new()),
        FieldType::Option(inner) | FieldType::List(inner) => selection(schema, inner, next, alias, depth),
        FieldType::Object(index) => object(schema, *index, next, alias, depth),
        FieldType::Union(index) => {
            let mut out = String::from("{ __typename ");
            for member in &schema.unions[*index as usize].members {
                if next(4) != 0 {
                    if let Some(inner) = object(schema, *member, next, alias, depth) {
                        out.push_str(&format!("... on {} {inner} ", schema.objects[*member as usize].name));
                    }
                }
            }
            Some(out + "}")
        }
    }
}

/// A selection set on an object: fields that need no argument, to a depth.
fn object(schema: &GqlSchema, index: u32, next: &mut dyn FnMut(usize) -> usize, alias: &mut u32, depth: u32) -> Option<String> {
    let fields: Vec<_> = schema.objects[index as usize]
        .slots
        .iter()
        .flatten()
        .filter(|f| f.args.iter().all(|a| a.optional))
        .filter(|f| depth < 3 || matches!(f.ty, FieldType::Leaf { .. }))
        .collect();
    if fields.is_empty() {
        return None;
    }
    let mut out = String::from("{ ");
    let mut any = false;
    for _ in 0..1 + next(fields.len().min(6) + 1) {
        let field = fields[next(fields.len())];
        let Some(inner) = selection(schema, &field.ty, next, alias, depth + 1) else { continue };
        *alias += 1;
        out.push_str(&format!("k{alias}: {}{inner} ", field.name));
        any = true;
    }
    if !any {
        out.push_str("__typename ");
    }
    Some(out + "}")
}

fn cpp_model(name: &str, handlers: &CustomHandlers, count: usize) {
    let published =
        Published::from_bytes(&std::fs::read(fixture(&format!("pql_cpp_{name}_schema.bin"))).unwrap()).unwrap();
    let schema = &published.schema;
    let mut seed = 0x9e37_79b9_7f4a_7c15u64 ^ name.len() as u64;
    let mut next = move |n: usize| {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        (seed % n as u64) as usize
    };
    let mut cases = String::new();
    let mut queries = Vec::new();
    while queries.len() < count {
        let mut alias = 0;
        let Some(text) = object(schema, schema.query, &mut next, &mut alias, 0) else { continue };
        let query = Query::new(schema, &text, None, &Variables::new(), Some(handlers))
            .unwrap_or_else(|e| panic!("{name}: {text}: {e}"));
        cases.push_str(&format!("{text}\t{}\n", hex(&request(&query))));
        queries.push(query);
    }
    let cases_path = fixture(&format!("pql_cpp_{name}_cases.tsv"));
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(&cases_path, &cases).unwrap();
    }
    assert_eq!(std::fs::read_to_string(&cases_path).expect("the cases fixture"), cases, "{name}: cases");

    let results_path = fixture(&format!("pql_cpp_{name}_results.tsv"));
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() && !std::path::Path::new(&results_path).exists() {
        return; // the C++ test answers the cases next
    }
    let results = std::fs::read_to_string(results_path).expect("the results the C++ test records");
    let results: Vec<(&str, &str)> = results.lines().map(|line| line.split_once('\t').unwrap()).collect();
    assert_eq!(results.len(), queries.len(), "{name}: one result per case");
    let mut with_errors = 0;
    for ((query, (answer, text_response)), case) in queries.iter().zip(&results).zip(cases.lines()) {
        let response = query
            .response_json(schema, Some(handlers), &unhex(answer))
            .unwrap_or_else(|e| panic!("{name}: {case}: {e}"));
        with_errors += usize::from(response.contains("\"errors\""));
        assert_eq!(response, *text_response, "{name}: {}", case.split('\t').next().unwrap());
    }
    println!("{name}: {} queries, {with_errors} with field errors", queries.len());
}

#[test]
fn the_cpp_fixtures_answer_as_their_text_engine_does() {
    use psio::pssz::PsszError;
    let mut handlers = CustomHandlers::new();
    // gqlt::AccountName: an extensible record of one u64 (a one-byte header,
    // then the value), written as `acct-<n>`.
    handlers.add(
        "AccountName",
        |bytes: &[u8]| match bytes {
            [8, value @ ..] if value.len() == 8 => {
                Ok(format!("acct-{}", u64::from_le_bytes(value.try_into().unwrap())))
            }
            _ => Err(PsszError::new("AccountName: not its wire form")),
        },
        |text: &str| {
            let n: u64 = text.strip_prefix("acct-").and_then(|n| n.parse().ok()).ok_or(PsszError::new("AccountName"))?;
            let mut out = vec![8u8];
            out.extend_from_slice(&n.to_le_bytes());
            Ok(out)
        },
    );
    // gqls::AccountNumber: 8 bytes, written as `a<n>`.
    handlers.add(
        "AccountNumber",
        |bytes: &[u8]| match <[u8; 8]>::try_from(bytes) {
            Ok(value) => Ok(format!("a{}", u64::from_le_bytes(value))),
            Err(_) => Err(PsszError::new("AccountNumber: not its wire form")),
        },
        |text: &str| {
            let n: u64 = text.strip_prefix('a').and_then(|n| n.parse().ok()).ok_or(PsszError::new("AccountNumber"))?;
            Ok(n.to_le_bytes().to_vec())
        },
    );
    cpp_model("gqlt", &handlers, 150);
    cpp_model("gqls", &handlers, 150);
}
