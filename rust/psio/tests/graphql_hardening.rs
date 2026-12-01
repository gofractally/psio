//! What a request must not be able to do, whatever it holds: give an
//! argument a value its type does not have, get an answer larger than the
//! service allows, or have part of a mutation run before the request is
//! refused for what follows. The C++ twin is
//! `cpp/tests/graphql_pql_hardening_tests.cpp`.
//!
//! The requests are built by hand, so that they hold what no client writes.

use psio::graphql::{execute_mutation, execute_with, respond_with_mutation, Limits};
use psio::{GraphqlObject, PsszPack, PsszUnpack, ToPsszSchema};
use std::cell::{Cell, RefCell};

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, ToPsszSchema, GraphqlObject)]
struct Row {
    name: String,
    n: u32,
}

struct Root;
#[psio::graphql_object(name = "Query")]
impl Root {
    fn tiny(&self, v: i8) -> i32 {
        i32::from(v)
    }
    fn small(&self, v: i16) -> i32 {
        i32::from(v)
    }
    fn byte(&self, v: u8) -> i32 {
        i32::from(v)
    }
    fn ratio(&self, v: f64) -> f64 {
        v
    }
    fn flag(&self, v: bool) -> bool {
        v
    }
    fn maybe(&self, v: Option<i8>) -> i32 {
        v.map_or(1000, i32::from)
    }
    fn blob(&self, n: u32) -> String {
        "x".repeat(n as usize)
    }
    fn numbers(&self, n: u32) -> Vec<u64> {
        vec![7; n as usize]
    }
    fn rows(&self, n: u32) -> Vec<Row> {
        vec![Row { name: "a row's name".into(), n: 1 }; n as usize]
    }
    fn names(&self, n: u32) -> Vec<String> {
        vec!["a name that is not short".to_string(); n as usize]
    }
}
// Query slots, in the order of the methods.
const TINY: u16 = 0;
const SMALL: u16 = 1;
const BYTE: u16 = 2;
const RATIO: u16 = 3;
const FLAG: u16 = 4;
const MAYBE: u16 = 5;
const BLOB: u16 = 6;
const NUMBERS: u16 = 7;
const ROWS: u16 = 8;
const NAMES: u16 = 9;

#[derive(Default)]
struct Mutation {
    counter: Cell<i32>,
    last: RefCell<String>,
}
#[psio::graphql_object(name = "Mutation")]
impl Mutation {
    fn bump(&self, by: i32) -> i32 {
        self.counter.set(self.counter.get() + by);
        self.counter.get()
    }
    fn note(&self, text: String) -> i32 {
        *self.last.borrow_mut() = text;
        self.counter.set(self.counter.get() + 1);
        self.counter.get()
    }
    fn step(&self, by: i8) -> i32 {
        self.counter.set(self.counter.get() + i32::from(by));
        self.counter.get()
    }
}
const BUMP: u16 = 0;
const NOTE: u16 = 1;
const STEP: u16 = 2;

const SET: u16 = 0x1000;
const ARGS: u16 = 0x2000;
const LAST: u16 = 0x8000;

#[derive(Default, Clone)]
struct Request {
    operation: u8,
    units: Vec<u16>,
    heap: Vec<u8>,
}

impl Request {
    fn mutation() -> Self {
        Request { operation: 1, ..Default::default() }
    }
    /// A field with one argument whose value is `small` itself.
    fn with(mut self, slot: u16, small: u16) -> Self {
        self.units.extend([slot | ARGS, LAST | small]);
        self
    }
    /// A field with one argument whose value is these bytes in the heap.
    fn with_bytes(mut self, slot: u16, bytes: &[u8]) -> Self {
        self.units.extend([slot | ARGS, LAST | 1 << 8, self.heap.len() as u16]);
        self.heap.extend_from_slice(bytes);
        self
    }
    /// ... whose value is a string: its byte count, then its bytes.
    fn with_text(self, slot: u16, text: &[u8]) -> Self {
        let mut bytes = (text.len() as u16).to_le_bytes().to_vec();
        bytes.extend_from_slice(text);
        self.with_bytes(slot, &bytes)
    }
    fn pql(&self) -> Vec<u8> {
        let mut out = vec![b'p', 1, self.operation, 0];
        out.extend((self.units.len() as u16).to_le_bytes());
        out.extend((self.heap.len() as u16).to_le_bytes());
        for unit in &self.units {
            out.extend(unit.to_le_bytes());
        }
        out.extend(&self.heap);
        out
    }
}

/// The data of a query, or nothing when it is refused.
fn ask(request: &Request, limits: &Limits) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    execute_with(&Root, &request.pql(), limits, &mut out).ok().map(|_| out)
}

/// The last four bytes of the data: the value of a query's last Int.
fn last_int(request: Request) -> Option<i32> {
    let data = ask(&request, &Limits::default())?;
    Some(i32::from_le_bytes(data[data.len() - 4..].try_into().unwrap()))
}

#[test]
fn an_integer_argument_is_a_value_of_its_type_or_the_request_is_refused() {
    assert_eq!(last_int(Request::default().with(TINY, 127)), Some(127));
    assert_eq!(last_int(Request::default().with(TINY, 0)), Some(0));
    assert_eq!(last_int(Request::default().with_bytes(TINY, &[(-56i8) as u8])), Some(-56));
    assert_eq!(last_int(Request::default().with(SMALL, 200)), Some(200));
    assert_eq!(last_int(Request::default().with(BYTE, 255)), Some(255));
    assert_eq!(last_int(Request::default().with(MAYBE, 5)), Some(5));
    // 128..255 is not an i8: it is not -128..-1.
    for v in 128..256u16 {
        assert_eq!(last_int(Request::default().with(TINY, v)), None, "{v}");
        assert_eq!(last_int(Request::default().with(MAYBE, v)), None, "{v} in an option");
    }
    // A float and a bool are not written as small integers.
    assert!(ask(&Request::default().with(RATIO, 1), &Limits::default()).is_none());
    assert!(ask(&Request::default().with(FLAG, 2), &Limits::default()).is_none());
}

#[test]
fn an_answer_is_never_larger_than_the_service_allows() {
    for limit in [16usize, 64, 300, 4096] {
        let limits = Limits { max_response_bytes: limit, ..Limits::default() };
        for n in [0u32, 1, 3, 9, 40, 200, 5000] {
            for slot in [BLOB, NUMBERS, NAMES] {
                if let Some(data) = ask(&Request::default().with_bytes(slot, &n.to_le_bytes()), &limits) {
                    assert!(data.len() <= limit, "limit {limit} slot {slot} n {n}: {} bytes", data.len());
                }
            }
            // A list of records: a selection set of both fields under `rows`.
            let rows = Request { operation: 0, units: vec![ROWS | SET | ARGS, 2, LAST | 1 << 8, 0, 0, 1], heap: n.to_le_bytes().to_vec() };
            if let Some(data) = ask(&rows, &limits) {
                assert!(data.len() <= limit, "limit {limit} rows {n}: {} bytes", data.len());
            }
            // The whole answer, with its envelope and its field errors.
            let answer = psio::graphql::respond(&Root, &rows.pql(), &limits);
            assert!(answer[0] == 1 || answer.len() - 5 <= limit, "limit {limit} rows {n}: {} bytes", answer.len());
        }
    }
    // What fits is answered.
    let limits = Limits { max_response_bytes: 4096, ..Limits::default() };
    assert!(ask(&Request::default().with_bytes(BLOB, &100u32.to_le_bytes()), &limits).is_some());
    assert!(ask(&Request::default().with_bytes(NUMBERS, &100u32.to_le_bytes()), &limits).is_some());
}

#[test]
fn a_mutation_that_is_refused_for_an_argument_has_run_nothing() {
    let limits = Limits::default();
    // The well-formed mutation runs, in order.
    let mutation = Mutation::default();
    let request = Request::mutation().with_bytes(BUMP, &5i32.to_le_bytes()).with_text(NOTE, b"hello").with(STEP, 3);
    let answer = respond_with_mutation(&Root, &mutation, &request.pql(), &limits);
    assert_eq!(answer[0], 0);
    assert_eq!(mutation.counter.get(), 9);
    assert_eq!(*mutation.last.borrow(), "hello");

    // One field that changes the state, then one whose argument is not a value.
    let first = Request::mutation().with_bytes(BUMP, &5i32.to_le_bytes());
    let mut too_long = first.clone().with_text(NOTE, b"abc");
    let count_at = too_long.heap.len() - 5;
    too_long.heap[count_at] = 100;
    let mut cut = first.clone().with_bytes(BUMP, &1i32.to_le_bytes());
    cut.heap.pop();
    let mut null = first.clone();
    null.units.extend([BUMP | ARGS, LAST | 2 << 8]);
    let mut missing = first.clone();
    missing.units.push(BUMP);
    for (what, request) in [
        ("an i8 out of range", first.clone().with(STEP, 200)),
        ("a string that is not text", first.clone().with_text(NOTE, b"\xff\xfe")),
        ("a string longer than the heap", too_long),
        ("an integer that runs past the heap", cut),
        ("null for a required argument", null),
        ("a required argument that is missing", missing),
    ] {
        let mutation = Mutation::default();
        let answer = respond_with_mutation(&Root, &mutation, &request.pql(), &limits);
        assert_eq!(answer[0], 1, "{what}: {}", String::from_utf8_lossy(&answer[1..]));
        assert_eq!(mutation.counter.get(), 0, "{what}: nothing was run");
        assert!(mutation.last.borrow().is_empty(), "{what}");
        let mut out = Vec::new();
        assert!(execute_mutation(&mutation, &request.pql(), &limits, &mut out).is_err(), "{what}");
        assert_eq!(mutation.counter.get(), 0, "{what}: nothing was run");
        assert!(out.is_empty(), "{what}");
    }
}

/// The client does not write what the service refuses: an integer that is
/// no value of the argument's type is an error where the query is compiled.
/// The schema is `fixtures/pql_hardening_schema.bin`, which the other
/// clients' tests compile the same texts against.
#[test]
fn the_client_refuses_an_integer_that_is_no_value_of_the_type() {
    use psio::graphql::{schema_with_mutation, Query, Variables};
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/pql_hardening_schema.bin");
    let bytes = psio::pssz::encode::<psio::Pssz, _>(&schema);
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(path, &bytes).unwrap();
    }
    assert_eq!(std::fs::read(path).unwrap(), bytes, "PSIO_WRITE_FIXTURES=1 rewrites the fixture");
    let compile = |text: &str| Query::new(&schema, text, None, &Variables::new(), None);
    for text in ["{ tiny(v: 128) }", "{ tiny(v: 200) }", "{ tiny(v: 255) }", "{ tiny(v: -129) }", "{ maybe(v: 200) }",
                 "{ byte(v: 256) }", "{ byte(v: -1) }", "mutation { step(by: 200) }"] {
        assert!(compile(text).is_err(), "{text}");
    }
    for (text, value) in [("{ tiny(v: 127) }", 127), ("{ tiny(v: -128) }", -128), ("{ byte(v: 255) }", 255), ("{ small(v: 200) }", 200)] {
        let query = compile(text).unwrap_or_else(|e| panic!("{text}: {e}"));
        let mut out = Vec::new();
        psio::graphql::execute(&Root, &query.pql, &mut out).unwrap_or_else(|e| panic!("{text}: {e:?}"));
        assert_eq!(i32::from_le_bytes(out[out.len() - 4..].try_into().unwrap()), value, "{text}");
    }
}
