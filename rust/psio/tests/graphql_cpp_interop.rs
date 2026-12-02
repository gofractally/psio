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
        recorded.iter().zip(&queries).map(|(case, query)| format!("{}\t{}\n", case.name, hex(&request(query).unwrap()))).collect();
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

/// Queries with arguments, per model: the generated ones above only use
/// fields that need none. Each resolver here gives back what it was given
/// (or a value made from it), so the response shows the argument arrived as
/// written: integers at their limits and as immediates, strings with
/// escapes, floats, booleans, enums, 64-bit integers past 2^53, bytes, a
/// time, a custom scalar, an input object with and without its optional
/// fields, lists and lists of lists, null and absent optionals, arguments
/// in another order than declared, and the page arguments.
fn with_arguments(name: &str) -> &'static [&'static str] {
    match name {
        "gqlt" => &[
            r#"{ echo(text: "hello") }"#,
            r#"{ echo(text: "") }"#,
            r#"{ echo(text: "a\"b\\c\n\u00e9\ud83d\ude00") }"#,
            "{ add(a: 2, b: 3) }",
            "{ add(b: 1, a: 2) }",
            "{ add(a: -2147483648, b: 2147483647) }",
            "{ add(a: 255, b: 256) }",
            "{ tiny(v: 127) }",
            "{ tiny(v: -128) }",
            "{ tiny(v: -1) }",
            "{ tiny(v: 0) }",
            "{ describe(filter: {names: []}) }",
            r#"{ describe(filter: {status: frozen, minCount: -3, names: ["a", "b"], range: {lo: 1, hi: 2}}) }"#,
            r#"{ describe(filter: {status: null, minCount: null, names: ["x"], range: null}) }"#,
            r#"{ describe(filter: {range: {hi: 9, lo: -9}, names: ["n"], minCount: 2147483647, status: closed}) }"#,
            "{ ints(values: []) }",
            "{ ints(values: [1, -2, 300, 70000, -2147483648, 2147483647]) }",
            "{ total(grid: []) }",
            "{ total(grid: [[1, 2], [], [3]]) }",
            "{ flip(status: active) }",
            "{ flip(status: closed) }",
            r#"{ owner(name: "acct-41") }"#,
            "{ big(value: 0) }",
            "{ big(value: 255) }",
            "{ big(value: 256) }",
            // (Not `big(value: 9007199254740992)` or more: the pql clients take an
            // integer literal from 2^53 up for a 64-bit argument, the C++ text
            // engine wants it as a string, so the two responses differ.)
            "{ big(value: 9007199254740991) }",
            r#"{ big(value: "18446744073709551615") }"#,
            "{ half(value: 3) }",
            "{ half(value: -0.5) }",
            "{ half(value: 1e300) }",
            r#"{ maybe(text: "t") }"#,
            "{ maybe(text: null) }",
            "{ maybe }",
            "{ risky(ok: true) }",
            "{ risky(ok: false) }",
            "{ squares(first: 4) }",
            "{ squares(first: 0) }",
            r#"{ a: add(a: 1, b: 2) b: add(a: 3, b: 4) c: echo(text: "x") d: tiny(v: 5) e: big(value: 7) f: half(value: 1) }"#,
            "{ accounts(first: 2) { edges { cursor } pageInfo { hasNextPage hasPreviousPage } } }",
            "{ accounts(last: 1) { edges { cursor } pageInfo { hasNextPage hasPreviousPage } } }",
            "{ accounts(first: 0) { edges { cursor } } }",
            "{ itemPages(first: 1) { edges { cursor } } }",
            r#"{ accountsOf(owner: "acct-1", first: 1) { edges { cursor } } }"#,
        ],
        "gqls" => &[
            r#"{ getAccount(accountName: "a1") { __typename } }"#,
            r#"{ getAccount(accountName: "a999999") { __typename } }"#,
            r#"{ getAccounts(accountNames: []) { __typename } }"#,
            r#"{ getAccounts(accountNames: ["a1", "a2", "a999999"]) { __typename } }"#,
            "{ accounts(first: 2) { edges { cursor } pageInfo { hasNextPage } } }",
            r#"{ accounts(gt: "a1", first: 2) { edges { cursor } } }"#,
            r#"{ accounts(ge: "a1", le: "a3", last: 1) { edges { cursor } } }"#,
            r#"{ accounts(lt: "a3", gt: null) { edges { cursor } } }"#,
            r#"{ accountsFrom(start: "a2", first: 1) { edges { cursor } } }"#,
            "{ blocks(gt: 1, lt: 5, first: 2) { edges { cursor } } }",
            "{ blocks(ge: 0, le: 0) { edges { cursor } } }",
            "{ block(blockNum: 3) { __typename } }",
            "{ history(inviteId: 1, first: 2) { edges { cursor } } }",
            "{ peers(first: 1) { edges { cursor } } }",
        ],
        _ => &[],
    }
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
        cases.push_str(&format!("{text}\t{}\n", hex(&request(&query).unwrap())));
        queries.push(query);
    }
    for text in with_arguments(name) {
        let query = Query::new(schema, text, None, &Variables::new(), Some(handlers))
            .unwrap_or_else(|e| panic!("{name}: {text}: {e}"));
        cases.push_str(&format!("{text}\t{}\n", hex(&request(&query).unwrap())));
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

// ── Prepared queries: a Rust client, a C++ service ──────────────────────────
//
// Queries with variables are prepared here against the schema the C++
// library publishes (docs/pql.md 3, 4). Each call is two requests in
// `pql_cpp_prepared_requests.tsv`: the prepared query followed by the values
// of its parameters, and (`<name> inline`) the same text compiled with the
// values in it. Then requests no client writes. The C++ test answers them
// (`pql_cpp_prepared_answers.tsv`); read back here, the answer to a prepared
// request must be the GraphQL response of the inline one, and a refusal must
// give the reason the Rust service gives.

/// A prepared query and the variables of each call of it. `recorded`: the
/// case of `pql_rust_rtokens.json` that the first call is, with its values
/// in the text.
struct PreparedCase {
    name: &'static str,
    text: &'static str,
    calls: &'static [&'static str],
    recorded: Option<&'static str>,
}

const PREPARED: &[PreparedCase] = &[
    PreparedCase {
        name: "token",
        text: "query($id: String!) { token(tokenId: $id) { precision id nftId currentSupply maxIssuedSupply symbol owner settings { untransferable } } }",
        calls: &[r#"{"id": "2"}"#, r#"{"id": "1"}"#, r#"{"id": "3"}"#, r#"{"id": "none"}"#],
        recorded: Some("fetch_token"),
    },
    PreparedCase {
        name: "balances",
        text: "query($user: AccountNumber!, $first: Int, $after: String) { userBalances(user: $user, first: $first, after: $after) { nodes { tokenId balance symbol precision account } } }",
        calls: &[
            r#"{"user": "alice"}"#,
            r#"{"user": "alice", "first": 2}"#,
            r#"{"user": "alice", "first": 1, "after": "0"}"#,
            r#"{"user": "alice", "first": null, "after": null}"#,
            r#"{"user": "alice", "first": 300}"#,
            r#"{"user": "bob"}"#,
        ],
        recorded: Some("userBalances"),
    },
    PreparedCase {
        name: "pending",
        text: "query($user: AccountNumber!, $token: Int = 2, $n: Int = 50) { userPending(user: $user, tokenId: $token, first: $n) { nodes { sharedBal { token { id symbol precision iconHash owner settings { untransferable } } balance creditor debitor } } } }",
        calls: &[r#"{"user": "alice"}"#, r#"{"user": "alice", "token": 1}"#, r#"{"user": "alice", "token": null, "n": 1}"#],
        recorded: Some("userPending"),
    },
    PreparedCase {
        name: "changes",
        text: "query($token: Int!, $account: AccountNumber!, $who: [String!], $action: String, $n: Int = 2, $after: String) { page: balChanges(tokenId: $token, account: $account, counterParties: $who, action: $action, first: $n, after: $after) { edges { cursor node { amount who: counterParty } } pageInfo { hasNextPage endCursor } } mine: userBalances(user: $account, first: 300) { nodes { tokenId balance } } }",
        calls: &[
            r#"{"token": 1, "account": "alice", "who": ["bob", "carol"], "action": "credited", "after": "0"}"#,
            r#"{"token": 1, "account": "alice"}"#,
            r#"{"token": 1, "account": "alice", "who": [], "n": 300}"#,
            r#"{"token": 2, "account": "alice", "who": ["bob"], "action": null, "n": null}"#,
            r#"{"token": 1, "account": "carol"}"#,
        ],
        recorded: Some("(synthetic) paged+filtered"),
    },
    PreparedCase {
        name: "one parameter twice",
        text: "query($u: AccountNumber!, $n: Int = 1) { a: userSettings(user: $u) { account settings { autoDebit } } b: userBalances(user: $u, first: $n) { nodes { tokenId } } c: userBalances(user: $u, last: $n) { nodes { tokenId } } }",
        calls: &[r#"{"u": "alice"}"#, r#"{"u": "alice", "n": 2}"#],
        recorded: None,
    },
];

/// A request no client writes, made from call 1 of "balances" (`first`: 2)
/// by `change`, which is given where the values start; and the answer a
/// service gives it: `Err` the reason it is refused for, `Ok` the call of
/// "balances" it is then the same request as.
struct RawRequest {
    name: &'static str,
    change: fn(&mut Vec<u8>, usize),
    answer: Result<usize, &'static str>,
}

const RAW: &[RawRequest] = &[
    RawRequest { name: "no values at all", change: |body, values| body.truncate(values), answer: Err("the parameter values are cut short") },
    RawRequest { name: "the values cut in their offsets", change: |body, values| body.truncate(values + 5), answer: Err("the parameter values are cut short") },
    RawRequest {
        name: "one value too few",
        change: |body, values| body[values] = 2,
        answer: Err("the request does not give one value per parameter"),
    },
    RawRequest {
        name: "an offset inside the offsets",
        change: |body, values| body[values + 4] = 6,
        answer: Err("a parameter value outside the request's values"),
    },
    RawRequest {
        name: "an offset past the values",
        change: |body, values| body[values + 5] = 0x7f,
        answer: Err("a parameter value outside the request's values"),
    },
    RawRequest {
        name: "an integer that runs past the values",
        change: |body, _| {
            body.pop();
        },
        answer: Err("an argument value outside the heap"),
    },
    RawRequest {
        name: "a required parameter without a value",
        change: |body, values| body[values + 2..values + 4].copy_from_slice(&[0, 0]),
        answer: Err("a required parameter has no value"),
    },
    RawRequest {
        name: "null for a parameter declared non-null",
        change: |body, values| body[values + 2..values + 4].copy_from_slice(&[1, 0]),
        answer: Err("null for a parameter that is not nullable"),
    },
    RawRequest {
        name: "a parameter with flags that mean nothing",
        change: |body, values| body[values - 4 * 3] |= 0x40,
        answer: Err("a parameter the service cannot read"),
    },
    RawRequest {
        name: "a default outside the heap",
        change: |body, values| body[values - 4 * 2..values - 4 * 2 + 4].copy_from_slice(&[2, 0, 9, 0]),
        answer: Err("a parameter the service cannot read"),
    },
    RawRequest {
        name: "values larger than a request can carry",
        change: |body, _| body.extend(std::iter::repeat(0).take(70_000)),
        answer: Err("the parameter values are larger than a request can carry"),
    },
    RawRequest {
        name: "bytes after the values that no parameter uses",
        change: |body, _| body.extend_from_slice(&[0xff, 0xfe, 0xfd]),
        answer: Ok(1),
    },
    RawRequest {
        name: "the page size null instead",
        change: |body, values| body[values + 4..values + 6].copy_from_slice(&[1, 0]),
        answer: Ok(3),
    },
    RawRequest { name: "another signature", change: |body, _| body[0] ^= 1, answer: Err("") },
];

/// The data of an answer: what follows its length.
fn data_of(answer: &[u8]) -> &[u8] {
    assert_eq!(answer[0], 0);
    let length = u32::from_le_bytes(answer[1..5].try_into().unwrap()) as usize;
    &answer[5..5 + length]
}

#[test]
fn a_rust_client_sends_prepared_queries_to_the_cpp_service() {
    let published = Published::from_bytes(&std::fs::read(fixture("pql_cpp_schema.bin")).unwrap()).unwrap();
    let schema = &published.schema;
    let mut handlers = CustomHandlers::new();
    handlers.add_type::<AccountNumber>().unwrap();
    let writing = std::env::var_os("PSIO_WRITE_FIXTURES").is_some();

    // What this client sends: per call the prepared request, then the same
    // text with the values in it.
    let mut requests = String::new();
    let mut expected: Vec<(String, Query, Option<(String, Query)>)> = Vec::new();
    for case in PREPARED {
        let prepared = Query::prepare(schema, case.text, None, &Variables::new(), Some(&handlers))
            .unwrap_or_else(|e| panic!("{}: {e}", case.name));
        assert!(!prepared.parameters.is_empty(), "{}", case.name);
        for (index, variables) in case.calls.iter().enumerate() {
            let name = format!("{} #{index}", case.name);
            let values = psio::graphql::variables_from_json(variables).unwrap();
            let body = prepared.request(schema, &values, Some(&handlers)).unwrap_or_else(|e| panic!("{name}: {e}"));
            let inline = Query::new(schema, case.text, None, &values, Some(&handlers)).unwrap_or_else(|e| panic!("{name}: {e}"));
            assert_eq!(inline.pql[3], 0, "{name}: the values are in the query");
            assert_eq!(inline.signature, prepared.signature, "{name}: one signature");
            requests.push_str(&format!("{name}\t{}\n", hex(&body)));
            requests.push_str(&format!("{name} inline\t{}\n", hex(&request(&inline).unwrap())));
            expected.push((name.clone(), prepared.clone(), Some((format!("{name} inline"), inline))));
        }
    }
    let balances = Query::prepare(schema, PREPARED[1].text, None, &Variables::new(), Some(&handlers)).unwrap();
    let good = balances
        .request(schema, &psio::graphql::variables_from_json(PREPARED[1].calls[1]).unwrap(), Some(&handlers))
        .unwrap();
    let values_at = 8 + balances.pql.len();
    assert_eq!(good[values_at..values_at + 2], [3, 0], "three parameters");
    for raw in RAW {
        let mut body = good.clone();
        (raw.change)(&mut body, values_at);
        requests.push_str(&format!("{}\t{}\n", raw.name, hex(&body)));
    }
    let requests_path = fixture("pql_cpp_prepared_requests.tsv");
    if writing {
        std::fs::write(&requests_path, &requests).unwrap();
    }
    assert_eq!(std::fs::read_to_string(&requests_path).expect("the prepared requests fixture"), requests);

    // The answers the C++ service gave.
    let answers_path = fixture("pql_cpp_prepared_answers.tsv");
    if writing && !std::path::Path::new(&answers_path).exists() {
        return; // the C++ test answers the requests next
    }
    let answers = std::fs::read_to_string(answers_path).expect("the answers the C++ test records");
    let answers: std::collections::HashMap<&str, Vec<u8>> =
        answers.lines().map(|line| line.split_once('\t').unwrap()).map(|(name, hex)| (name, unhex(hex))).collect();
    assert_eq!(answers.len(), requests.lines().count(), "one answer per request");

    let recorded: Vec<Recorded> =
        serde_json::from_str(&std::fs::read_to_string(fixture("pql_rust_rtokens.json")).unwrap()).unwrap();
    let read = |query: &Query, name: &str| {
        query.response_json(schema, Some(&handlers), &answers[name]).unwrap_or_else(|e| panic!("{name}: {e}"))
    };
    let (mut with_data, mut with_errors) = (0, 0);
    for (name, prepared, inline) in &expected {
        let (inline_name, inline) = inline.as_ref().unwrap();
        // The answer to the query with its values in it: the same GraphQL
        // response, and byte for byte the same answer unless a field failed
        // (a field error's path is in unit indices, and a value in the
        // query's heap takes a unit that a parameter does not).
        let response = read(prepared, name);
        assert_eq!(response, read(inline, inline_name), "{name}");
        let (answer, inline_answer) = (&answers[name.as_str()], &answers[inline_name.as_str()]);
        assert_eq!(hex(data_of(answer)), hex(data_of(inline_answer)), "{name}");
        if !response.contains("\"errors\"") {
            assert_eq!(hex(answer), hex(inline_answer), "{name}");
        }
        assert!(response.starts_with("{\"data\":"), "{name}: {response}");
        with_data += 1;
        with_errors += usize::from(response.contains("\"errors\""));
    }
    assert_eq!(with_data, PREPARED.iter().map(|case| case.calls.len()).sum::<usize>());
    assert_eq!(with_errors, 2, "\"bob\" and \"carol\" are not who is asking");
    // The first call of a case that is a recorded one: the response the
    // Rust service gives for that text.
    for case in PREPARED {
        let Some(recorded_name) = case.recorded else { continue };
        let recorded = recorded.iter().find(|r| r.name == recorded_name).expect(recorded_name);
        let (name, prepared, _) = expected.iter().find(|(name, ..)| *name == format!("{} #0", case.name)).unwrap();
        assert_eq!(read(prepared, name), recorded.response, "{name} is \"{recorded_name}\"");
    }

    // Requests no client writes: refused in the words of the Rust service
    // (rust/psio/src/graphql/exec.rs), or the answer of the request it is.
    for raw in RAW {
        let answer = &answers[raw.name];
        match raw.answer {
            Err("") => assert_eq!(answer, &[2u8], "{}", raw.name),
            Err(reason) => {
                assert_eq!(answer.first(), Some(&1), "{}", raw.name);
                assert_eq!(std::str::from_utf8(&answer[1..]).unwrap(), reason, "{}", raw.name);
                assert_eq!(
                    balances.response_json(schema, Some(&handlers), answer).unwrap(),
                    psio::graphql::request_error(reason),
                    "{}",
                    raw.name
                );
            }
            Ok(call) => assert_eq!(hex(answer), hex(&answers[format!("balances #{call}").as_str()]), "{}", raw.name),
        }
    }
}
