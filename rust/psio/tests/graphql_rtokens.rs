//! `psio::graphql` against the model of psibase's tokens query service that
//! the C++ experiment (experiments/pql-rtokens) uses.
//!
//! `fixtures/pql_rtokens_golden.json` was written by the C++ side: for each
//! query text, the pql bytes its compiler produced, the PSSZ response its
//! executor wrote, and the JSON `data` of the C++ text engine. This Rust
//! model has the same types, slots and rows, so the Rust compiler, executor
//! and transcoder must reproduce all three byte for byte.

use psio::graphql::{self, execute, schema_of, GqlSchema, Query, Variables};
use psio::json::TextForm;
use psio::pssz::dynamic::CustomHandlers;
use psio::{GraphqlObject, PsszPack, PsszUnpack, ToPsszSchema};

// ── The model ───────────────────────────────────────────────────────────────

/// A number on the wire, a name in JSON and GraphQL.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PsszPack, PsszUnpack, ToPsszSchema)]
#[psio(transparent, custom = "AccountNumber")]
pub struct AccountNumber {
    pub value: u64,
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
psio::graphql_scalar!(AccountNumber);

fn acct(name: &str) -> AccountNumber {
    AccountNumber { value: psio::compress_name::name_to_number(name) }
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct TokenFlagsJson {
    untransferable: bool,
    unrecallable: bool,
}
#[derive(Clone, Debug, GraphqlObject)]
pub struct BalanceFlagsJson {
    auto_debit: bool,
    keep_zero_balances: bool,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct Token {
    id: u32,
    nft_id: u32,
    precision: u8,
    owner: Option<AccountNumber>,
    current_supply: String,
    issued_supply: String,
    max_issued_supply: String,
    burned_supply: String,
    settings: TokenFlagsJson,
    symbol: Option<AccountNumber>,
    icon_hash: Option<String>,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct Balance {
    account: AccountNumber,
    token_id: u32,
    balance: String,
    settings: BalanceFlagsJson,
    symbol: Option<AccountNumber>,
    icon_hash: Option<String>,
    precision: u8,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct SharedBalance {
    creditor: AccountNumber,
    debitor: AccountNumber,
    token_id: u32,
    token: Token,
    balance: String,
    symbol: Option<AccountNumber>,
    icon_hash: Option<String>,
    precision: u8,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct UserPendingRecord {
    shared_bal_id: u64,
    shared_bal: SharedBalance,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct UserConfig {
    account: AccountNumber,
    flags: u8,
    settings: BalanceFlagsJson,
}

#[derive(Clone, Debug, GraphqlObject)]
pub struct Block {
    block_num: u32,
    block_time: String,
}
#[derive(Clone, Debug, GraphqlObject)]
pub struct BalanceEvent {
    block: Option<Block>,
    token_id: u32,
    account: AccountNumber,
    counter_party: AccountNumber,
    action: String,
    amount: String,
    memo: String,
}

#[derive(Clone, Debug, Default, GraphqlObject)]
pub struct PageInfo {
    has_previous_page: bool,
    has_next_page: bool,
    start_cursor: Option<String>,
    end_cursor: Option<String>,
}

// The Relay connection shape psibase exposes: `edges { node cursor }`, the
// `nodes` shortcut, `pageInfo`. One page holds references to its rows; the
// edges are built only when they are selected.
macro_rules! connection {
    ($node:ident, $edge:ident, $connection:ident) => {
        #[derive(GraphqlObject)]
        pub struct $edge<'a> {
            node: &'a $node,
            cursor: String,
        }
        #[derive(GraphqlObject)]
        #[graphql(complex)]
        pub struct $connection<'a> {
            #[graphql(skip)]
            rows: Vec<&'a $node>,
            #[graphql(skip)]
            base: usize,
            page_info: PageInfo,
        }
        #[psio::graphql_object(complex)]
        impl<'a> $connection<'a> {
            fn edges(&self) -> Vec<$edge<'a>> {
                self.rows
                    .iter()
                    .enumerate()
                    .map(|(i, row)| $edge { node: row, cursor: (self.base + i).to_string() })
                    .collect()
            }
            fn nodes(&self) -> &Vec<&'a $node> {
                &self.rows
            }
        }
        impl<'a> $connection<'a> {
            fn page(all: Vec<&'a $node>, first: Option<i32>, last: Option<i32>, after: &Option<String>) -> Self {
                let mut begin = match after {
                    Some(cursor) => (cursor.parse::<usize>().unwrap_or(0) + 1).min(all.len()),
                    None => 0,
                };
                let mut end = all.len();
                if let Some(first) = first.and_then(|n| usize::try_from(n).ok()) {
                    if begin + first < end {
                        end = begin + first;
                    }
                }
                if let Some(last) = last.and_then(|n| usize::try_from(n).ok()) {
                    if end - begin > last {
                        begin = end - last;
                    }
                }
                let mut page_info =
                    PageInfo { has_previous_page: begin > 0, has_next_page: end < all.len(), ..Default::default() };
                if begin < end {
                    page_info.start_cursor = Some(begin.to_string());
                    page_info.end_cursor = Some((end - 1).to_string());
                }
                Self { rows: all[begin..end].to_vec(), base: begin, page_info }
            }
        }
    };
}
connection!(Balance, BalanceEdge, BalanceConnection);
connection!(UserPendingRecord, UserPendingRecordEdge, UserPendingRecordConnection);
connection!(BalanceEvent, BalanceEventEdge, BalanceEventConnection);

pub struct Db {
    tokens: Vec<Token>,
    balances: Vec<Balance>,
    pending: Vec<UserPendingRecord>,
    events: Vec<BalanceEvent>,
}

/// `scale` multiplies the rows: 1 for the checks, more for timing.
fn make_db(scale: u32) -> Db {
    let token = |id, nft_id, precision, owner: Option<&str>, supply: [&str; 4], flags: (bool, bool),
                 symbol: Option<&str>, icon: Option<&str>| Token {
        id,
        nft_id,
        precision,
        owner: owner.map(acct),
        current_supply: supply[0].into(),
        issued_supply: supply[1].into(),
        max_issued_supply: supply[2].into(),
        burned_supply: supply[3].into(),
        settings: TokenFlagsJson { untransferable: flags.0, unrecallable: flags.1 },
        symbol: symbol.map(acct),
        icon_hash: icon.map(String::from),
    };
    let tokens = vec![
        token(1, 11, 4, Some("symbol"), ["1000000.0000", "1000000.0000", "21000000.0000", "0.0000"], (false, false),
              Some("psi"), None),
        token(2, 12, 8, Some("alice"), ["250.00000000", "300.00000000", "1000.00000000", "50.00000000"],
              (true, false), Some("btc"), Some("5f2a9c0e7b1d4a63")),
        token(3, 13, 2, None, ["42.00", "42.00", "100.00", "0.00"], (false, true), None, None),
    ];
    let balances = (0..3 * scale)
        .map(|i| {
            let t = &tokens[(i % 3) as usize];
            Balance {
                account: acct("alice"),
                token_id: t.id + 3 * (i / 3),
                balance: format!("{}.2500", 1523 + 7 * i),
                settings: BalanceFlagsJson { auto_debit: i % 2 == 0, keep_zero_balances: i % 3 == 2 },
                symbol: t.symbol,
                icon_hash: t.icon_hash.clone(),
                precision: t.precision,
            }
        })
        .collect();
    let pending = (0..2 * scale)
        .map(|i| {
            let t = &tokens[(i % 2) as usize];
            UserPendingRecord {
                shared_bal_id: u64::from(901 + i),
                shared_bal: SharedBalance {
                    creditor: acct(if i % 2 == 1 { "carol" } else { "bob" }),
                    debitor: acct("alice"),
                    token_id: t.id,
                    token: t.clone(),
                    balance: format!("{}.5000", 12 + i),
                    symbol: t.symbol,
                    icon_hash: t.icon_hash.clone(),
                    precision: t.precision,
                },
            }
        })
        .collect();
    let actions = ["credited", "debited", "uncredited", "credited", "debited"];
    let events = (0..5 * scale)
        .map(|i| BalanceEvent {
            block: (i % 2 == 1)
                .then(|| Block { block_num: 1000 + i, block_time: format!("2026-11-30T12:00:0{}Z", i % 10) }),
            token_id: 1,
            account: acct("alice"),
            counter_party: acct(if i % 2 == 1 { "bob" } else { "carol" }),
            action: actions[(i % 5) as usize].into(),
            amount: format!("{}.0000", 10 + i),
            memo: if i % 5 == 2 { "refund for order 7".into() } else { String::new() },
        })
        .collect();
    Db { tokens, balances, pending, events }
}

#[derive(GraphqlObject)]
#[graphql(complex, name = "Query")]
pub struct QueryRoot<'a> {
    #[graphql(skip)]
    db: &'a Db,
    #[graphql(skip)]
    auth: Option<AccountNumber>,
}

const DENIED: &str = "permission denied: the user must authorize your app to make this query.";

#[psio::graphql_object(complex)]
impl<'a> QueryRoot<'a> {
    fn token(&self, token_id: String) -> Option<&'a Token> {
        self.db.tokens.iter().find(|t| t.id.to_string() == token_id)
    }
    fn user_settings(&self, user: AccountNumber) -> UserConfig {
        UserConfig { account: user, flags: 1, settings: BalanceFlagsJson { auto_debit: true, keep_zero_balances: false } }
    }
    fn user_balances(
        &self,
        user: AccountNumber,
        first: Option<i32>,
        last: Option<i32>,
        before: Option<String>,
        after: Option<String>,
    ) -> Result<BalanceConnection<'a>, &'static str> {
        let _ = before;
        if self.auth != Some(user) {
            return Err(DENIED);
        }
        Ok(BalanceConnection::page(self.db.balances.iter().collect(), first, last, &after))
    }
    fn user_pending(
        &self,
        user: AccountNumber,
        token_id: Option<u32>,
        first: Option<i32>,
        last: Option<i32>,
        before: Option<String>,
        after: Option<String>,
    ) -> Result<UserPendingRecordConnection<'a>, &'static str> {
        let _ = before;
        if self.auth != Some(user) {
            return Err(DENIED);
        }
        let rows = self.db.pending.iter().filter(|r| token_id.is_none_or(|id| r.shared_bal.token_id == id)).collect();
        Ok(UserPendingRecordConnection::page(rows, first, last, &after))
    }
    #[allow(clippy::too_many_arguments)]
    fn bal_changes(
        &self,
        token_id: u32,
        account: AccountNumber,
        counter_parties: Option<Vec<String>>,
        excluded_counter_parties: Option<Vec<String>>,
        action: Option<String>,
        amount_min: Option<String>,
        amount_max: Option<String>,
        memo: Option<String>,
        first: Option<i32>,
        last: Option<i32>,
        before: Option<String>,
        after: Option<String>,
    ) -> Result<BalanceEventConnection<'a>, &'static str> {
        let _ = (excluded_counter_parties, amount_min, amount_max, memo, before);
        if self.auth != Some(account) {
            return Err(DENIED);
        }
        let rows = self
            .db
            .events
            .iter()
            .filter(|e| e.token_id == token_id && action.as_ref().is_none_or(|a| e.action == *a))
            .filter(|e| match &counter_parties {
                Some(parties) if !parties.is_empty() => {
                    let name = psio::compress_name::number_to_name(e.counter_party.value);
                    parties.iter().any(|p| name.contains(p.as_str()))
                }
                _ => true,
            })
            .collect();
        Ok(BalanceEventConnection::page(rows, first, last, &after))
    }
}

// ── The checks ──────────────────────────────────────────────────────────────

#[derive(serde::Deserialize)]
struct Golden {
    name: String,
    text: String,
    pql: String,
    pssz: String,
    errors: usize,
    data: String,
}

fn unhex(text: &str) -> Vec<u8> {
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).expect("hex")).collect()
}

fn golden() -> Vec<Golden> {
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/pql_rtokens_golden.json");
    serde_json::from_str(&std::fs::read_to_string(path).expect("the fixture")).expect("JSON")
}

fn handlers() -> CustomHandlers {
    let mut handlers = CustomHandlers::new();
    handlers.add_type::<AccountNumber>().unwrap();
    handlers
}

#[test]
fn the_cpp_queries_responses_and_text_are_reproduced() {
    let db = make_db(1);
    let root = QueryRoot { db: &db, auth: Some(acct("alice")) };
    let schema = schema_of::<QueryRoot>().unwrap();
    let handlers = handlers();
    for case in golden() {
        let query = Query::new(&schema, &case.text, None, &Variables::new(), Some(&handlers))
            .unwrap_or_else(|e| panic!("{}: {e}", case.name));
        // The C++ experiment writes a list argument as a count and elements;
        // here it is the PSSZ of the list. Every other query is the same bytes.
        if !case.text.contains('[') {
            assert_eq!(query.pql, unhex(&case.pql), "{}: pql", case.name);
        }
        let mut wire = Vec::new();
        let errors = execute(&root, &query.pql, &mut wire).unwrap_or_else(|e| panic!("{}: {}", case.name, e.0));
        assert_eq!(wire, unhex(&case.pssz), "{}: the PSSZ response", case.name);
        assert_eq!(errors.len(), case.errors, "{}: field errors", case.name);
        let reader = query.reader(&schema, Some(&handlers)).unwrap();
        assert_eq!(reader.nodes().1, 0, "{}: every node of the response type is read directly", case.name);
        assert_eq!(reader.to_json(&wire).unwrap(), case.data, "{}: the JSON data", case.name);
        // The existing schema-driven decoder reads the same text.
        let slow = psio::pssz::dynamic::json::pssz_to_json_with::<psio::IJson>(
            &schema.ir, &query.response, &wire, &handlers,
        )
        .unwrap();
        assert_eq!(slow.0, case.data, "{}: pssz_to_json", case.name);

        // Text in, JSON out.
        let response = graphql::run(&root, &schema, &case.text, &Variables::new(), Some(&handlers));
        assert!(response.starts_with(&format!("{{\"data\":{}", case.data)), "{}: run: {response}", case.name);
        assert_eq!(response.contains("\"errors\""), case.errors > 0, "{}", case.name);
    }
}

#[test]
fn the_schema_is_a_pssz_value() {
    let schema = schema_of::<QueryRoot>().unwrap();
    let bytes = psio::pssz::try_encode::<psio::Pssz, GqlSchema>(&schema).unwrap();
    let back = psio::pssz::decode_strict::<psio::Pssz, GqlSchema>(&bytes).unwrap();
    assert_eq!(back, schema);
    let query = schema.objects[schema.query as usize].clone();
    assert_eq!(query.name, "Query");
    // Hidden members keep their slots.
    assert!(query.slots[0].is_none() && query.slots[1].is_none());
    assert_eq!(query.field("balChanges").unwrap().0, 6);
    assert_eq!(query.field("balChanges").unwrap().1.args.len(), 12);
    println!("schema: {} object types, {} bytes as PSSZ", schema.objects.len(), bytes.len());
    // The C++ library reads and writes the same bytes
    // (cpp/tests/graphql_pql_tests.cpp): the fixture is this schema.
    let fixture = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/gql_schema_rtokens.bin");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(fixture, &bytes).unwrap();
    }
    assert_eq!(std::fs::read(fixture).expect("the fixture (PSIO_WRITE_FIXTURES=1 writes it)"), bytes);
}

#[test]
fn fragments_variables_and_directives_are_resolved_before_sending() {
    let db = make_db(1);
    let root = QueryRoot { db: &db, auth: Some(acct("alice")) };
    let schema = schema_of::<QueryRoot>().unwrap();
    let handlers = handlers();
    let plain = r#"{ userBalances(user: "alice", first: 2) { nodes { tokenId balance } pageInfo { hasNextPage } } }"#;
    let fancy = r#"
        query Balances($who: AccountNumber!, $n: Int = 2, $more: Boolean!, $cursor: String) {
          userBalances(user: $who, first: $n, after: $cursor) {
            ...Page
            nodes { tokenId ... on Balance { balance } precision @include(if: $more) }
            nodes { balance symbol @skip(if: true) }
          }
        }
        fragment Page on BalanceConnection { pageInfo { hasNextPage } nodes { tokenId } }"#;
    let variables = graphql::variables_from_json(r#"{"who":"alice","more":false}"#).unwrap();
    let a = Query::new(&schema, plain, None, &Variables::new(), Some(&handlers)).unwrap();
    let b = Query::new(&schema, fancy, None, &variables, Some(&handlers)).unwrap();
    // Same selection, in another order (pageInfo first).
    let run = |q: &Query| {
        let mut wire = Vec::new();
        execute(&root, &q.pql, &mut wire).unwrap();
        q.reader(&schema, Some(&handlers)).unwrap().to_json(&wire).unwrap()
    };
    assert_eq!(
        run(&a),
        r#"{"userBalances":{"nodes":[{"tokenId":1,"balance":"1523.2500"},{"tokenId":2,"balance":"1530.2500"}],"pageInfo":{"hasNextPage":true}}}"#
    );
    assert_eq!(
        run(&b),
        r#"{"userBalances":{"pageInfo":{"hasNextPage":true},"nodes":[{"tokenId":1,"balance":"1523.2500"},{"tokenId":2,"balance":"1530.2500"}]}}"#
    );

    for (text, expected) in [
        ("{ nope }", "Cannot query field \"nope\" on type \"Query\"."),
        ("{ token { id } }", "Argument \"tokenId\" of field \"token\" is required."),
        ("{ token(tokenId: \"1\") }", "Field \"token\" needs a selection of subfields."),
        ("{ token(tokenId: \"1\") { id { x } } }", "Field \"id\" has no subfields to select."),
        ("{ token(tokenId: \"1\", x: 1) { id } }", "Unknown argument \"x\" on field \"token\"."),
        ("{ userSettings(user: \"Not A Name\") { flags } }", "has an invalid value"),
        ("{ a: token(tokenId: \"1\") { id } a: token(tokenId: \"2\") { id } }", "conflict"),
        ("{ token(tokenId: \"1\") { ...F } } fragment F on Balance { balance }", "cannot be spread on \"Token\""),
        ("{ token(tokenId: \"1\") { id @skip(if: true) } }", "Nothing is selected on \"Token\"."),
        ("mutation { token(tokenId: \"1\") { id } }", "This service has no mutations."),
        ("subscription { token(tokenId: \"1\") { id } }", "Subscriptions are not supported."),
        ("{ __schema { types { name } } }", "answered from the schema"),
        ("query($id: String!) { token(tokenId: $id) { id } }", "Variable \"$id\" is required."),
    ] {
        let error = Query::new(&schema, text, None, &Variables::new(), Some(&handlers)).unwrap_err();
        assert!(error.message.contains(expected), "{text}: {}", error.message);
    }
}

#[test]
fn malformed_pql_is_refused_or_runs_and_never_panics() {
    let db = make_db(1);
    let root = QueryRoot { db: &db, auth: Some(acct("alice")) };
    let schema = schema_of::<QueryRoot>().unwrap();
    let handlers = handlers();
    let mut seed = 0x2545_f491_4f6c_dd1du64;
    let mut next = move || {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed
    };
    let (mut tried, mut refused) = (0usize, 0usize);
    let mut wire = Vec::new();
    for case in golden() {
        let good = Query::new(&schema, &case.text, None, &Variables::new(), Some(&handlers)).unwrap().pql;
        let mut run = |bad: &[u8]| {
            wire.clear();
            tried += 1;
            if execute(&root, bad, &mut wire).is_err() {
                refused += 1;
                assert!(wire.is_empty(), "a refused query leaves the output as it was");
            }
        };
        for cut in 0..good.len() {
            run(&good[..cut]);
        }
        for at in 0..good.len() {
            for bit in 0..8 {
                let mut bad = good.clone();
                bad[at] ^= 1 << bit;
                run(&bad);
            }
        }
        for _ in 0..2000 {
            let mut bad = good.clone();
            for _ in 0..1 + next() % 4 {
                let at = 8 + (next() % (bad.len() as u64 - 8)) as usize;
                bad[at] = next() as u8;
            }
            run(&bad);
        }
    }
    println!("malformed pql: {tried} buffers, {refused} refused, {} ran", tried - refused);
    assert!(refused > tried / 2);
}

/// Timings, not a check: `cargo test --release -p psio --test graphql_rtokens -- --ignored --nocapture`.
#[test]
#[ignore]
fn timings() {
    fn ns_per_call(mut f: impl FnMut()) -> f64 {
        let mut best = f64::MAX;
        for _ in 0..5 {
            let mut iterations = 1u64;
            loop {
                let start = std::time::Instant::now();
                for _ in 0..iterations {
                    f();
                }
                let ns = start.elapsed().as_nanos() as f64;
                if ns > 5e7 {
                    best = best.min(ns / iterations as f64);
                    break;
                }
                iterations *= 4;
            }
        }
        best
    }
    let db = make_db(20); // 60 balances, 40 pending, 100 events
    let root = QueryRoot { db: &db, auth: Some(acct("alice")) };
    let schema = schema_of::<QueryRoot>().unwrap();
    let handlers = handlers();
    println!(
        "{:<27} | {:>9} | {:>9} {:>9} {:>7} | {:>9} | {:>7} {:>7}",
        "query", "execute", "transcode", "old path", "speedup", "compile", "pssz B", "json B"
    );
    let mut sums = [0f64; 4];
    for case in golden() {
        let query = Query::new(&schema, &case.text, None, &Variables::new(), Some(&handlers)).unwrap();
        let mut wire = Vec::new();
        // service: pql in, PSSZ out
        let exec = ns_per_call(|| {
            wire.clear();
            execute(&root, &query.pql, &mut wire).unwrap();
        });
        // client: PSSZ to JSON, directly and through a Value tree
        let reader = query.reader(&schema, Some(&handlers)).unwrap();
        let mut json = Vec::new();
        let fast = ns_per_call(|| {
            json.clear();
            reader.transcode(&wire, &mut json).unwrap();
        });
        let slow = ns_per_call(|| {
            let text = psio::pssz::dynamic::json::pssz_to_json_with::<psio::IJson>(
                &schema.ir, &query.response, &wire, &handlers,
            )
            .unwrap();
            std::hint::black_box(text);
        });
        // client: text to pql and the response type
        let compile = ns_per_call(|| {
            std::hint::black_box(Query::new(&schema, &case.text, None, &Variables::new(), Some(&handlers)).unwrap());
        });
        for (sum, value) in sums.iter_mut().zip([exec, fast, slow, compile]) {
            *sum += value;
        }
        println!(
            "{:<27} | {:>9.0} | {:>9.0} {:>9.0} {:>6.1}x | {:>9.0} | {:>7} {:>7}",
            case.name, exec, fast, slow, slow / fast, compile, wire.len(), json.len()
        );
    }
    println!(
        "{:<27} | {:>9.0} | {:>9.0} {:>9.0} {:>6.1}x | {:>9.0} |",
        "sum", sums[0], sums[1], sums[2], sums[2] / sums[1], sums[3]
    );
}

/// What this side sends and answers, for the C++ library to reproduce
/// (cpp/tests/graphql_pql_tests.cpp): per query text, the request body a
/// client sends, the service's answer, and the GraphQL response a client
/// reads from it. The schema they are against is `gql_schema_rtokens.bin`.
#[test]
fn the_requests_and_answers_are_the_recorded_ones() {
    use psio::graphql::service::{answer, request};
    let db = make_db(1);
    let root = QueryRoot { db: &db, auth: Some(acct("alice")) };
    let schema = schema_of::<QueryRoot>().unwrap();
    let handlers = handlers();
    let hex = |bytes: &[u8]| bytes.iter().map(|b| format!("{b:02x}")).collect::<String>();
    let mut rows = Vec::new();
    for case in golden() {
        let query = Query::new(&schema, &case.text, None, &Variables::new(), Some(&handlers)).unwrap();
        let body = request(&query).unwrap();
        let reply = answer(&root, &body, &psio::graphql::Limits::default());
        let json = query.response_json(&schema, Some(&handlers), &reply).unwrap();
        rows.push(serde_json::json!({
            "name": case.name, "text": case.text, "request": hex(&body), "answer": hex(&reply), "response": json,
        }));
    }
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    let fixture = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/pql_rust_rtokens.json");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(fixture, &text).unwrap();
    }
    assert_eq!(std::fs::read_to_string(fixture).expect("the fixture (PSIO_WRITE_FIXTURES=1 writes it)"), text);
}
