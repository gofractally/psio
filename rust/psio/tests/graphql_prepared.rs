//! Prepared queries: a query compiled once, whose variables are parameters
//! that each request gives the values of (docs/pql.md, "Parameters").
//!
//! * the conformance corpus every client replays
//!   (`conformance/pql/prepared.json`, against `prepared-schema.bin`),
//!   recorded here from this service;
//! * a prepared request is answered as the same query compiled with its
//!   values in it: the same data bytes, the same response;
//! * what cannot be prepared, and why;
//! * what a request's values must not be able to do (the twin of
//!   `graphql_hardening.rs` for the values a request carries).

use psio::graphql::prepared::{self, Answer, Values};
use psio::graphql::service::{answer_with_mutation, request};
use psio::graphql::{
    self, schema_with_mutation, to_graphql, Connection, GqlSchema, Limits, Query, Variables,
};
use psio::pssz::BoundedString;
use psio::{GraphqlObject, JsonText, PsszPack, PsszUnpack, ToPsszSchema};
use std::cell::{Cell, RefCell};

// ── The service ─────────────────────────────────────────────────────────────

#[derive(Clone, Copy, Debug, PartialEq, JsonText, PsszPack, PsszUnpack, ToPsszSchema)]
#[repr(u8)]
enum Color {
    #[psio(name = "RED")]
    Red = 0,
    #[psio(name = "GREEN")]
    Green = 1,
}
psio::graphql_scalar!(Color);

#[derive(Clone, Debug, PartialEq, JsonText, PsszPack, PsszUnpack, ToPsszSchema)]
struct Filter {
    min: u32,
    tags: Vec<String>,
    color: Option<Color>,
}
psio::graphql_scalar!(Filter);

#[derive(Clone, Debug, PartialEq, GraphqlObject, PsszPack, PsszUnpack)]
struct Item {
    id: u32,
    name: String,
    color: Color,
    tags: Vec<String>,
    note: Option<String>,
}

fn item(id: u32) -> Item {
    Item {
        id,
        name: format!("item {id}"),
        color: if id % 2 == 0 { Color::Green } else { Color::Red },
        tags: (0..id % 3).map(|t| format!("t{t}")).collect(),
        note: (id % 2 == 1).then(|| format!("note {id}")),
    }
}

/// The most rows `page` gives, whatever is asked.
const PAGE_CAP: u32 = 5;
/// The most rows `rows` gives.
const ROWS_CAP: u32 = 3;

#[derive(Default)]
struct Root {
    counter: Cell<u32>,
    names: RefCell<Vec<(u32, String)>>,
}

#[psio::graphql_object(name = "Query")]
impl Root {
    #[allow(clippy::too_many_arguments, clippy::many_single_char_names)]
    fn ints(&self, a: u8, b: i8, c: u16, d: i16, e: u32, f: i32, g: u64, h: i64) -> String {
        format!("{a} {b} {c} {d} {e} {f} {g} {h}")
    }
    fn floats(&self, x: f32, y: f64) -> f64 {
        f64::from(x) + y
    }
    fn flag(&self, on: bool) -> bool {
        !on
    }
    fn text(&self, s: String) -> String {
        format!("<{s}>")
    }
    fn short(&self, s: BoundedString<8>) -> String {
        format!("[{}]", s.0)
    }
    fn color(&self, c: Color) -> Color {
        c
    }
    fn opt(&self, n: Option<i32>, s: Option<String>, c: Option<Color>, on: Option<bool>) -> String {
        // Written so that a service in any language writes the same text.
        let c = c.map(|c| if c == Color::Red { "RED" } else { "GREEN" });
        format!(
            "n={} s={} c={} on={}",
            n.map_or("none".into(), |n| n.to_string()),
            s.map_or("none".into(), |s| format!("<{s}>")),
            c.unwrap_or("none"),
            on.map_or("none".into(), |on| on.to_string()),
        )
    }
    fn sum(&self, values: Vec<u32>) -> u32 {
        values.iter().fold(0, |sum, v| sum.wrapping_add(*v))
    }
    fn join(&self, words: Vec<String>, sep: Option<String>) -> String {
        words.join(sep.as_deref().unwrap_or(","))
    }
    fn items(&self, filter: Filter) -> Vec<Item> {
        (filter.min..filter.min.saturating_add(4))
            .map(item)
            .filter(|i| filter.color.is_none_or(|c| c == i.color))
            .filter(|i| filter.tags.iter().all(|t| i.tags.contains(t)))
            .collect()
    }
    fn filtered(&self, filter: Option<Filter>) -> u32 {
        filter.map_or(0, |f| f.min.wrapping_add(f.tags.len() as u32))
    }
    fn pair(&self, a: i32, b: i32) -> i32 {
        a.wrapping_mul(100).wrapping_add(b)
    }
    fn item(&self, id: u32) -> Option<Item> {
        (id < 100).then(|| item(id))
    }
    fn maybe(&self, fail: bool) -> Result<Item, String> {
        if fail {
            Err("it failed".into())
        } else {
            Ok(item(7))
        }
    }
    // A page of at most `PAGE_CAP` rows after the cursor `after`. (Not a
    // doc comment: that would be the field's description, and the corpus's
    // SDL is what every client writes from the schema's bytes, which carry
    // none.)
    fn page(&self, first: Option<u32>, after: Option<String>) -> Connection<Item> {
        let start = after.and_then(|c| c.strip_prefix('c').and_then(|n| n.parse::<u32>().ok())).map_or(0, |n| n.saturating_add(1));
        let count = first.unwrap_or(2).min(PAGE_CAP);
        Connection::new((start..start.saturating_add(count)).map(|i| (format!("c{i}"), item(i))), start > 0, true)
    }
    fn count(&self) -> u32 {
        self.counter.get()
    }
    // At most `ROWS_CAP` rows. Its page sizes are 16 and 8 bits wide: a
    // cost limit reads each at its own width.
    fn rows(&self, first: Option<u16>, last: Option<u8>) -> Vec<Item> {
        let count = first.map(u32::from).or(last.map(u32::from)).unwrap_or(2).min(ROWS_CAP);
        (0..count).map(item).collect()
    }
}

struct Mutation<'a> {
    root: &'a Root,
}

#[psio::graphql_object]
impl<'a> Mutation<'a> {
    fn bump(&self, by: u32) -> u32 {
        self.root.counter.set(self.root.counter.get().wrapping_add(by));
        self.root.counter.get()
    }
    fn rename(&self, id: u32, name: String) -> String {
        self.root.names.borrow_mut().push((id, name.clone()));
        format!("{id}={name}")
    }
}

fn schema() -> GqlSchema {
    schema_with_mutation::<Root, Mutation>().unwrap()
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn variables(json: &str) -> Variables {
    graphql::variables_from_json(json).unwrap()
}

fn prepare(schema: &GqlSchema, text: &str) -> Query {
    Query::prepare(schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"))
}

/// The answer of a fresh service to `body`.
fn ask(body: &[u8], limits: &Limits) -> Vec<u8> {
    let root = Root::default();
    answer_with_mutation(&root, &Mutation { root: &root }, body, limits)
}

fn reason(answer: &[u8]) -> String {
    assert_eq!(answer[0], 1, "refused: {answer:?}");
    String::from_utf8(answer[1..].to_vec()).unwrap()
}

// ── The corpus ──────────────────────────────────────────────────────────────

struct Case {
    name: &'static str,
    text: &'static str,
    /// The variables given a value when the query is prepared.
    bound: &'static str,
    /// The variables of each request; with a cost limit when the second is
    /// not zero.
    calls: &'static [(&'static str, u64)],
}

const CASES: &[Case] = &[
    Case {
        name: "every integer width",
        text: "query($a: Int!, $b: Int!, $c: Int!, $d: Int!, $e: Int!, $f: Int!, $g: UInt64!, $h: Int64!) {\n  ints(a: $a, b: $b, c: $c, d: $d, e: $e, f: $f, g: $g, h: $h)\n}",
        bound: "{}",
        calls: &[
            (r#"{"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8}"#, 0),
            (r#"{"a": 255, "b": -128, "c": 65535, "d": -32768, "e": 4294967295, "f": -2147483648, "g": "18446744073709551615", "h": "-9223372036854775808"}"#, 0),
            (r#"{"a": 0, "b": 0, "c": 0, "d": 0, "e": 0, "f": 0, "g": 0, "h": 0}"#, 0),
            // Not values of their types: the client does not send them.
            (r#"{"a": 256, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8}"#, 0),
            (r#"{"a": 1, "b": 128, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8}"#, 0),
            (r#"{"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": -1, "h": 8}"#, 0),
            (r#"{"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7}"#, 0),
            (r#"{"a": null, "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8}"#, 0),
            (r#"{"a": "1", "b": 2, "c": 3, "d": 4, "e": 5, "f": 6, "g": 7, "h": 8}"#, 0),
        ],
    },
    Case {
        name: "floats, a boolean, strings and an enum",
        text: "query($x: Float!, $y: Float!, $on: Boolean!, $s: String!, $t: BoundedString_8!, $c: Color!) {\n  floats(x: $x, y: $y)\n  flag(on: $on)\n  text(s: $s)\n  short(s: $t)\n  color(c: $c)\n}",
        bound: "{}",
        calls: &[
            (r#"{"x": 1.5, "y": 2.25, "on": true, "s": "hello", "t": "12345678", "c": "GREEN"}"#, 0),
            (r#"{"x": 0, "y": -1e3, "on": false, "s": "", "t": "", "c": "RED"}"#, 0),
            (r#"{"x": 3, "y": 4, "on": false, "s": "né \"q\" ☃ 😀", "t": "é", "c": "RED"}"#, 0),
            (r#"{"x": 1, "y": 2, "on": true, "s": "s", "t": "123456789", "c": "RED"}"#, 0),
            (r#"{"x": 1, "y": 2, "on": true, "s": "s", "t": "t", "c": "BLUE"}"#, 0),
            (r#"{"x": 1, "y": 2, "on": 1, "s": "s", "t": "t", "c": "RED"}"#, 0),
            (r#"{"x": "1", "y": 2, "on": true, "s": "s", "t": "t", "c": "RED"}"#, 0),
        ],
    },
    Case {
        name: "nullable and defaulted",
        text: "query($n: Int, $s: String = \"dflt\", $c: Color = GREEN, $on: Boolean) {\n  opt(n: $n, s: $s, c: $c, on: $on)\n}",
        bound: "{}",
        calls: &[
            ("{}", 0),
            (r#"{"n": -5, "s": "given", "c": "RED", "on": true}"#, 0),
            // Null is a value: it is not the default.
            (r#"{"n": null, "s": null, "c": null, "on": null}"#, 0),
            (r#"{"on": false}"#, 0),
            (r#"{"n": 7, "other": "a name the query does not have"}"#, 0),
        ],
    },
    Case {
        name: "lists as whole arguments",
        text: "query($values: [Int!]!, $words: [String!]!, $sep: String) {\n  sum(values: $values)\n  join(words: $words, sep: $sep)\n}",
        bound: "{}",
        calls: &[
            (r#"{"values": [1, 2, 3], "words": ["a", "b", "c"], "sep": "-"}"#, 0),
            (r#"{"values": [], "words": []}"#, 0),
            (r#"{"values": [4294967295], "words": ["", "x"], "sep": ""}"#, 0),
            (r#"{"values": [1, -2], "words": []}"#, 0),
            (r#"{"values": [1], "words": [null]}"#, 0),
            (r#"{"values": 1, "words": []}"#, 0),
        ],
    },
    Case {
        name: "input objects as whole arguments",
        text: "query($f: Filter!, $g: Filter) {\n  items(filter: $f) { id color tags }\n  filtered(filter: $g)\n}",
        bound: "{}",
        calls: &[
            (r#"{"f": {"min": 1, "tags": [], "color": "RED"}}"#, 0),
            (r#"{"f": {"min": 4, "tags": ["t0", "t1"]}, "g": {"min": 9, "tags": ["a", "b"], "color": null}}"#, 0),
            (r#"{"f": {"min": 1, "tags": []}, "g": null}"#, 0),
            (r#"{"f": {"min": 1}}"#, 0),
            (r#"{"f": {"min": 1, "tags": [], "color": "BLUE"}}"#, 0),
            // A member the type does not have: not sent with it dropped.
            (r#"{"f": {"min": 1, "tags": [], "limit": 5}}"#, 0),
            (r#"{"f": {"min": 1, "tags": []}, "g": {"min": 1, "tags": [], "color": "RED", "Min": 2}}"#, 0),
        ],
    },
    Case {
        name: "one parameter given to several arguments",
        text: "query($n: Int!, $m: Int = 3) {\n  both: pair(a: $n, b: $n)\n  one: pair(a: $n, b: 1)\n  swapped: pair(a: $m, b: $n)\n}",
        bound: "{}",
        calls: &[(r#"{"n": 7}"#, 0), (r#"{"n": -2, "m": 5}"#, 0)],
    },
    Case {
        name: "a page by parameters",
        text: "query($first: Int = 2, $after: String) {\n  page(first: $first, after: $after) {\n    edges { cursor node { id name } }\n    pageInfo { hasPreviousPage hasNextPage endCursor }\n  }\n}",
        bound: "{}",
        calls: &[
            ("{}", 0),
            (r#"{"first": 3}"#, 0),
            (r#"{"first": 3, "after": "c2"}"#, 0),
            (r#"{"first": 0}"#, 0),
            // More than the service gives: the cap is the service's.
            (r#"{"first": 1000}"#, 0),
            // Under a cost limit, the page a request asks for is what it costs.
            (r#"{"first": 3}"#, 40),
            (r#"{"first": 1000}"#, 40),
            ("{}", 40),
            ("{}", 8),
        ],
    },
    Case {
        name: "a mutation",
        text: "mutation($by: Int!, $id: Int!, $name: String = \"anon\") {\n  a: bump(by: $by)\n  b: bump(by: $by)\n  rename(id: $id, name: $name)\n}",
        bound: "{}",
        calls: &[(r#"{"by": 2, "id": 9, "name": "nine"}"#, 0), (r#"{"by": 300, "id": 1}"#, 0), (r#"{"id": 1}"#, 0)],
    },
    Case {
        name: "parameters beside values in the query, and a field error",
        text: "query($fail: Boolean = false, $id: Int!) {\n  item(id: $id) { id name note }\n  maybe(fail: $fail) { id }\n  far: item(id: 400) { id }\n  seven: pair(a: 7, b: 300)\n}",
        bound: "{}",
        calls: &[(r#"{"id": 3}"#, 0), (r#"{"id": 4, "fail": true}"#, 0), (r#"{"id": 500}"#, 0)],
    },
    Case {
        name: "a variable given its value when the query is prepared",
        text: "query($more: Boolean!, $id: Int!, $tag: String!) {\n  item(id: $id) { id name @include(if: $more) note @skip(if: $more) }\n  items(filter: {min: 1, tags: [$tag]}) { id }\n}",
        bound: r#"{"more": true, "tag": "t0"}"#,
        calls: &[(r#"{"id": 4}"#, 0), (r#"{"id": 5, "more": false, "tag": "ignored"}"#, 0)],
    },
    Case {
        name: "a variable no argument uses is not a parameter",
        text: "query($a: Int!, $unused: Int, $b: Int!) { pair(a: $a, b: $b) }",
        bound: "{}",
        calls: &[(r#"{"a": 1, "b": 2}"#, 0), (r#"{"a": 1, "b": 2, "unused": 3}"#, 0)],
    },
    Case {
        name: "a default for a required argument",
        text: "query($id: Int = 1) { item(id: $id) { id } }",
        bound: "{}",
        calls: &[("{}", 0), (r#"{"id": 2}"#, 0), (r#"{"id": null}"#, 0)],
    },
    Case { name: "no variables: the query as it always was", text: "{ item(id: 3) { id name } count }", bound: "{}", calls: &[("{}", 0)] },
    Case {
        name: "page sizes of 16 and 8 bits",
        text: "query($first: Int = 2, $last: Int) {\n  rows(first: $first, last: $last) { id }\n}",
        bound: "{}",
        calls: &[
            ("{}", 0),
            (r#"{"first": 300, "last": 200}"#, 0),
            // A cost limit reads `first` as the two bytes it is: 300 rows
            // of one field, and the field itself.
            (r#"{"first": 300, "last": 200}"#, 301),
            (r#"{"first": 300, "last": 200}"#, 300),
            (r#"{"first": null, "last": 200}"#, 201),
            (r#"{"first": null, "last": 200}"#, 200),
            (r#"{"first": 65535}"#, 65535),
            (r#"{"first": 65536}"#, 0),
        ],
    },
    // Every kind of value, written in the query and as a default: each is
    // written back as the literal GraphQL has for it (an enum's value as
    // its name, not a string), and that text compiles to the same bytes.
    Case {
        name: "every kind of value written in the query",
        text: "{\n  ints(a: 1, b: -2, c: 300, d: -300, e: 70000, f: -70000, g: 18446744073709551615, h: -9223372036854775808)\n  floats(x: 1.5, y: -2e3)\n  flag(on: true)\n  text(s: \"a \\\"q\\\" \\\\ \\n ☃\")\n  short(s: \"abc\")\n  color(c: GREEN)\n  opt(n: null, s: \"RED\", c: RED, on: false)\n  sum(values: [1, 2, 300])\n  join(words: [\"a\", \"GREEN\", \"\"], sep: null)\n  items(filter: {min: 1, tags: [\"t0\"], color: GREEN}) { id }\n  filtered(filter: {min: 2, tags: [], color: null})\n  none: filtered(filter: null)\n  rows(first: 300, last: 7) { id }\n}",
        bound: "{}",
        calls: &[("{}", 0)],
    },
    Case {
        name: "every kind of value as a default",
        text: "query($b: Int = -2, $g: UInt64 = 18446744073709551615, $x: Float = 1.5, $on: Boolean = true, $s: String = \"a \\\"q\\\" GREEN\", $t: BoundedString_8 = \"abc\", $c: Color = GREEN, $values: [Int!] = [1, 2, 300], $words: [String!] = [\"RED\", \"\"], $f: Filter = {min: 1, tags: [\"t0\"], color: RED}, $first: Int = 300) {\n  pair(a: $b, b: $b)\n  ints(a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: $g, h: 8)\n  floats(x: $x, y: 2)\n  flag(on: $on)\n  text(s: $s)\n  short(s: $t)\n  color(c: $c)\n  sum(values: $values)\n  join(words: $words)\n  items(filter: $f) { id color }\n  rows(first: $first) { id }\n}",
        bound: "{}",
        calls: &[("{}", 0), (r#"{"c": "RED", "f": {"min": 2, "tags": [], "color": "GREEN"}, "first": 1}"#, 0), (r#"{"c": "GREEN", "first": 400}"#, 300)],
    },
    // What cannot be prepared.
    Case { name: "a parameter inside a list", text: "query($a: Int!) { sum(values: [$a, 2]) }", bound: "{}", calls: &[] },
    Case {
        name: "a parameter inside an input object",
        text: "query($m: Int!) { items(filter: {min: $m, tags: []}) { id } }",
        bound: "{}",
        calls: &[],
    },
    Case {
        name: "a parameter that decides what is selected",
        text: "query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }",
        bound: "{}",
        calls: &[],
    },
    Case { name: "a declared type that is not the argument's", text: "query($id: String!) { item(id: $id) { id } }", bound: "{}", calls: &[] },
    Case { name: "a list declared for a value", text: "query($id: [Int!]!) { item(id: $id) { id } }", bound: "{}", calls: &[] },
    Case { name: "a nullable parameter for a required argument", text: "query($id: Int) { item(id: $id) { id } }", bound: "{}", calls: &[] },
    Case {
        name: "one parameter for two wire types",
        text: "query($n: Int!) { pair(a: $n, b: $n) item(id: $n) { id } }",
        bound: "{}",
        calls: &[],
    },
    Case { name: "a variable that is not defined", text: "query($a: Int!) { pair(a: $a, b: $b) }", bound: "{}", calls: &[] },
    Case { name: "a default that is no value of the type", text: "query($id: Int = \"x\") { item(id: $id) { id } }", bound: "{}", calls: &[] },
    Case {
        name: "an input object with a member its type does not have",
        text: "{ items(filter: {min: 1, tags: [], limit: 5}) { id } }",
        bound: "{}",
        calls: &[],
    },
    Case {
        name: "a default with a member its type does not have",
        text: "query($f: Filter = {min: 1, tags: [], limit: 5}) { items(filter: $f) { id } }",
        bound: "{}",
        calls: &[],
    },
    Case {
        name: "a bound variable whose declared type is not the argument's",
        text: "query($id: String!, $n: Int!) { item(id: $id) { id } pair(a: $n, b: 1) }",
        bound: r#"{"id": 3}"#,
        calls: &[],
    },
];

/// Per text that cannot be prepared for the type its variable declares:
/// values with which compiling it for one request is refused too, in the
/// same words. A text is refused the same way whichever is done with it.
const INLINE: &[(&str, &str)] = &[
    ("a declared type that is not the argument's", r#"{"id": 3}"#),
    ("a list declared for a value", r#"{"id": 3}"#),
    ("a nullable parameter for a required argument", r#"{"id": 3}"#),
    ("a variable that is not defined", r#"{"a": 1}"#),
    ("a default that is no value of the type", "{}"),
    ("an input object with a member its type does not have", "{}"),
    ("a default with a member its type does not have", "{}"),
    ("a bound variable whose declared type is not the argument's", r#"{"id": 3, "n": 1}"#),
];

/// A request a client would not write, made from one it would.
struct Raw {
    name: &'static str,
    /// The corpus case whose first call it is made from.
    case: &'static str,
    change: fn(&Query, &mut Vec<u8>),
}

/// Where the values start in the request `body` of `query`.
fn values_at(query: &Query) -> usize {
    8 + query.pql.len()
}

const RAW: &[Raw] = &[
    Raw { name: "no values at all", case: "a page by parameters", change: |q, body| body.truncate(values_at(q)) },
    Raw { name: "the values cut in their count", case: "a page by parameters", change: |q, body| body.truncate(values_at(q) + 1) },
    Raw { name: "the values cut in their offsets", case: "a page by parameters", change: |q, body| body.truncate(values_at(q) + 4) },
    Raw {
        name: "one value too few",
        case: "a page by parameters",
        change: |q, body| {
            let at = values_at(q);
            let mut fewer = Values::new(1);
            fewer.value(&3i32);
            body.truncate(at);
            body.extend(fewer.finish().unwrap());
        },
    },
    Raw {
        name: "one value too many",
        case: "a page by parameters",
        change: |q, body| {
            let at = values_at(q);
            let mut more = Values::new(3);
            more.value(&3i32);
            more.nothing();
            more.value(&9i32);
            body.truncate(at);
            body.extend(more.finish().unwrap());
        },
    },
    Raw {
        name: "an offset inside the offsets",
        case: "a page by parameters",
        change: |q, body| {
            let at = values_at(q);
            body[at + 2..at + 4].copy_from_slice(&2u16.to_le_bytes());
        },
    },
    Raw {
        name: "an offset past the values",
        case: "a page by parameters",
        change: |q, body| {
            let at = values_at(q);
            let past = (body.len() - at + 1) as u16;
            body[at + 2..at + 4].copy_from_slice(&past.to_le_bytes());
        },
    },
    Raw {
        name: "an integer that runs past the values",
        case: "one parameter given to several arguments",
        change: |_, body| {
            body.pop();
        },
    },
    Raw {
        name: "a string longer than the values",
        case: "floats, a boolean, strings and an enum",
        change: |q, body| {
            // The fourth parameter is `$s`: its value starts with its byte count.
            let at = values_at(q);
            let s = at + usize::from(u16::from_le_bytes([body[at + 2 + 6], body[at + 2 + 7]]));
            body[s..s + 2].copy_from_slice(&500u16.to_le_bytes());
        },
    },
    Raw {
        name: "a string that is not text",
        case: "floats, a boolean, strings and an enum",
        change: |q, body| {
            let at = values_at(q);
            let s = at + usize::from(u16::from_le_bytes([body[at + 2 + 6], body[at + 2 + 7]]));
            body[s + 2] = 0xff;
        },
    },
    Raw {
        name: "a boolean that is neither",
        case: "floats, a boolean, strings and an enum",
        change: |q, body| {
            let at = values_at(q);
            let on = at + usize::from(u16::from_le_bytes([body[at + 2 + 4], body[at + 2 + 5]]));
            body[on] = 2;
        },
    },
    Raw {
        name: "an enum value that is not one",
        case: "floats, a boolean, strings and an enum",
        change: |q, body| {
            let at = values_at(q);
            let c = at + usize::from(u16::from_le_bytes([body[at + 2 + 10], body[at + 2 + 11]]));
            body[c] = 9;
        },
    },
    Raw {
        name: "a bounded string past its bound",
        case: "floats, a boolean, strings and an enum",
        change: |q, body| {
            // `$t` is the fifth parameter; put a longer string at the end
            // of the values and point it there.
            let at = values_at(q);
            let end = (body.len() - at) as u16;
            body[at + 2 + 8..at + 2 + 10].copy_from_slice(&end.to_le_bytes());
            body.extend(9u16.to_le_bytes());
            body.extend(b"123456789");
        },
    },
    Raw {
        name: "a required parameter without a value",
        case: "every integer width",
        change: |q, body| {
            let at = values_at(q);
            body[at + 2..at + 4].copy_from_slice(&0u16.to_le_bytes());
        },
    },
    Raw {
        name: "null for a parameter declared non-null",
        case: "every integer width",
        change: |q, body| {
            let at = values_at(q);
            body[at + 2..at + 4].copy_from_slice(&1u16.to_le_bytes());
        },
    },
    Raw {
        name: "an input object that is not one",
        case: "input objects as whole arguments",
        change: |q, body| {
            // The record's header says more fixed bytes than there are.
            let at = values_at(q);
            let f = at + usize::from(u16::from_le_bytes([body[at + 2], body[at + 3]]));
            body[f + 2] = 0xf0;
        },
    },
    Raw {
        name: "a list that is not one",
        case: "lists as whole arguments",
        change: |q, body| {
            // Three 4-byte integers and one byte more.
            let at = values_at(q);
            let values = at + usize::from(u16::from_le_bytes([body[at + 2], body[at + 3]]));
            body[values..values + 2].copy_from_slice(&13u16.to_le_bytes());
        },
    },
    Raw {
        name: "bytes after the values that no parameter uses",
        case: "lists as whole arguments",
        change: |_, body| body.extend([0xde, 0xad, 0xbe, 0xef]),
    },
    Raw {
        name: "another signature",
        case: "a page by parameters",
        change: |_, body| body[0] ^= 1,
    },
    Raw {
        name: "an argument that names a parameter the query does not have",
        case: "a page by parameters",
        change: |_, body| {
            // The first argument unit of `page`: the field unit and its
            // selection length come first.
            let unit = 8 + 8 + 2 * 2;
            assert_eq!(body[unit + 1] & 3, 3, "a parameter");
            body[unit] = 2;
        },
    },
    Raw {
        name: "a parameter with flags that mean nothing",
        case: "a page by parameters",
        change: |q, body| {
            let units = usize::from(u16::from_le_bytes([q.pql[4], q.pql[5]]));
            body[8 + 8 + 2 * units] |= 0x10;
        },
    },
    Raw {
        name: "a default outside the heap",
        case: "a page by parameters",
        change: |q, body| {
            let units = usize::from(u16::from_le_bytes([q.pql[4], q.pql[5]]));
            body[8 + 8 + 2 * units + 2] = 0xff;
        },
    },
    Raw {
        name: "a mutation whose second field has no value",
        case: "a mutation",
        change: |q, body| {
            // `$id` is the second parameter, and required.
            let at = values_at(q);
            body[at + 4..at + 6].copy_from_slice(&0u16.to_le_bytes());
        },
    },
    Raw {
        name: "a query without parameters followed by values",
        case: "no variables: the query as it always was",
        change: |_, body| body.extend([0, 0]),
    },
    Raw {
        name: "arguments out of order",
        case: "a page by parameters",
        change: |_, body| {
            // `page(first: $first, after: $after)`: its two argument units,
            // each still saying which is the last.
            let unit = 8 + 8 + 2 * 2;
            let (first, after) = (u16::from_le_bytes([body[unit], body[unit + 1]]), u16::from_le_bytes([body[unit + 2], body[unit + 3]]));
            assert_eq!((first >> 10 & 31, after >> 10 & 31, after >> 15), (0, 1, 1));
            body[unit..unit + 2].copy_from_slice(&(after & 0x7fff).to_le_bytes());
            body[unit + 2..unit + 4].copy_from_slice(&(first | 0x8000).to_le_bytes());
        },
    },
    Raw {
        name: "an argument given twice",
        case: "a page by parameters",
        change: |_, body| {
            // The second unit is for `first` again, with the other parameter.
            let unit = 8 + 8 + 2 * 2 + 2;
            body[unit + 1] &= !(31 << 2);
        },
    },
    Raw {
        name: "an input object with a member its type does not have",
        case: "input objects as whole arguments",
        change: |q, body| {
            // What a later version of `Filter` would write: a field after
            // the ones this service's has.
            #[derive(PsszPack)]
            struct Later {
                min: u32,
                tags: Vec<String>,
                color: Option<Color>,
                limit: Option<u32>,
            }
            let mut values = Values::new(2);
            values.value(&Later { min: 1, tags: Vec::new(), color: Some(Color::Red), limit: Some(5) });
            values.nothing();
            body.truncate(values_at(q));
            body.extend(values.finish().unwrap());
        },
    },
    Raw {
        name: "a costly query compiled for other definitions",
        case: "a page by parameters",
        change: |q, body| {
            // Call 0 asks for the default page; ask for 1000 rows instead.
            let mut values = Values::new(2);
            values.value(&1000u32);
            values.nothing();
            body.truncate(values_at(q));
            body.extend(values.finish().unwrap());
            body[0] ^= 1;
        },
    },
    Raw {
        name: "a costly query",
        case: "a page by parameters",
        change: |q, body| {
            let mut values = Values::new(2);
            values.value(&1000u32);
            values.nothing();
            body.truncate(values_at(q));
            body.extend(values.finish().unwrap());
        },
    },
];

/// The cost limit of the service that answers a hand-made request, when it
/// has one.
fn raw_limits(name: &str) -> Limits {
    let costly = matches!(name, "a costly query compiled for other definitions" | "a costly query");
    Limits { max_complexity: costly.then_some(40), ..Limits::default() }
}

fn parameters_json(query: &Query) -> serde_json::Value {
    query
        .parameters
        .iter()
        .map(|p| serde_json::json!({ "name": p.name, "type": p.type_name, "required": p.required, "nullable": p.nullable, "default": p.default.is_some() }))
        .collect()
}

/// The corpus of prepared queries, for every client: the schema a service
/// publishes (`conformance/pql/prepared-schema.bin`), and per query text the
/// prepared query (its bytes, its parameters, its text again), and per
/// request the variables, the request body, the service's answer and the
/// GraphQL response read from it — or the fact that the query cannot be
/// prepared, or the request not made. `PSIO_WRITE_FIXTURES=1` rewrites it.
#[test]
fn the_prepared_corpus_is_the_recorded_one() {
    let schema = schema();
    let schema_bytes = schema.to_bytes().unwrap();
    let mut queries = Vec::new();
    let mut prepared = std::collections::HashMap::new();
    let (mut answered, mut refused_by_client, mut not_prepared, mut refused_inline) = (0, 0, 0, 0);
    for case in CASES {
        let bound = variables(case.bound);
        let query = match Query::prepare(&schema, case.text, None, &bound, None) {
            Ok(query) => query,
            Err(why) => {
                assert!(case.calls.is_empty(), "{}: calls of what cannot be prepared", case.name);
                not_prepared += 1;
                let mut row = serde_json::json!({
                    "name": case.name, "text": case.text, "bound": case.bound, "prepares": false, "message": why.message,
                });
                // Compiled for one request with these values, the text is
                // refused as well, and for the same reason.
                if let Some((_, inline)) = INLINE.iter().find(|(name, _)| *name == case.name) {
                    let refused = Query::new(&schema, case.text, None, &variables(inline), None)
                        .expect_err(&format!("{}: compiled with {inline}", case.name));
                    assert_eq!(refused.message, why.message, "{}", case.name);
                    row["inline"] = (*inline).into();
                    refused_inline += 1;
                }
                queries.push(row);
                continue;
            }
        };
        let text = to_graphql(&schema, &query, None).unwrap_or_else(|e| panic!("{}: {e}", case.name));
        // The text of a prepared query prepares to the same query.
        let again = Query::prepare(&schema, &text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"));
        assert_eq!((&again.pql, &again.keys, again.signature), (&query.pql, &query.keys, query.signature), "{text}");
        assert_eq!(parameters_json(&again), parameters_json(&query), "{text}");
        let mut calls = Vec::new();
        for (call, cost) in case.calls {
            let values = variables(call);
            let limits = Limits { max_complexity: (*cost != 0).then_some(*cost), ..Limits::default() };
            let mut row = serde_json::json!({ "variables": call });
            if *cost != 0 {
                row["max_complexity"] = (*cost).into();
            }
            // The same text compiled with these values in it: it compiles
            // exactly when the request can be made, and is answered the same.
            let mut all = bound.clone();
            all.extend(values.iter().filter(|(name, _)| !bound.contains_key(*name)).map(|(n, v)| (n.clone(), v.clone())));
            let inline = Query::new(&schema, case.text, None, &all, None);
            match query.request(&schema, &values, None) {
                Ok(body) => {
                    let reply = ask(&body, &limits);
                    let inline = inline.unwrap_or_else(|e| panic!("{} {call}: {e}", case.name));
                    assert_eq!(inline.signature, query.signature, "{}", case.name);
                    // The same data bytes and the same response. (The whole
                    // answer is not always the same bytes: the path of a
                    // field error is in unit indices, and a value in the
                    // heap takes a unit that a parameter does not.)
                    let inline_reply = ask(&request(&inline).unwrap(), &limits);
                    let data = |answer: &[u8]| match answer[0] {
                        0 => answer[..5 + u32::from_le_bytes(answer[1..5].try_into().unwrap()) as usize].to_vec(),
                        _ => answer.to_vec(),
                    };
                    assert_eq!(data(&inline_reply), data(&reply), "{} {call}: as the values in the query", case.name);
                    row["request"] = hex(&body).into();
                    row["answer"] = hex(&reply).into();
                    row["response"] = query.response_json(&schema, None, &reply).unwrap().into();
                    assert_eq!(row["response"], inline.response_json(&schema, None, &inline_reply).unwrap());
                    answered += 1;
                }
                Err(_) => {
                    assert!(inline.is_err(), "{} {call}: the values compile into the query", case.name);
                    row["sent"] = false.into();
                    refused_by_client += 1;
                }
            }
            calls.push(row);
        }
        queries.push(serde_json::json!({
            "name": case.name, "text": case.text, "bound": case.bound,
            "query": hex(&query.pql), "signature": hex(&query.signature.to_le_bytes()),
            "parameters": parameters_json(&query), "graphql": text, "calls": calls,
        }));
        prepared.insert(case.name, query);
    }
    assert_eq!(
        (answered, refused_by_client, not_prepared, refused_inline),
        (51, 20, 12, 8),
        "what is answered, not sent, not prepared, and not compiled either"
    );

    let mut requests = Vec::new();
    for raw in RAW {
        let case = CASES.iter().find(|c| c.name == raw.case).unwrap();
        let query = &prepared[raw.case];
        let mut body = query.request(&schema, &variables(case.calls[0].0), None).unwrap();
        (raw.change)(query, &mut body);
        let limits = raw_limits(raw.name);
        let reply = ask(&body, &limits);
        let mut row = serde_json::json!({
            "name": raw.name, "query": raw.case, "request": hex(&body), "answer": hex(&reply),
            "response": query.response_json(&schema, None, &reply).unwrap(),
        });
        if let Some(most) = limits.max_complexity {
            row["max_complexity"] = most.into();
        }
        requests.push(row);
    }

    let text = serde_json::to_string_pretty(&serde_json::json!({ "queries": queries, "requests": requests })).unwrap() + "\n";
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(format!("{dir}/prepared-schema.bin"), &schema_bytes).unwrap();
        std::fs::write(format!("{dir}/prepared-schema.graphql"), graphql::to_sdl(&schema)).unwrap();
        std::fs::write(format!("{dir}/prepared.json"), &text).unwrap();
    }
    assert_eq!(std::fs::read(format!("{dir}/prepared-schema.bin")).expect("prepared-schema.bin"), schema_bytes);
    assert_eq!(std::fs::read_to_string(format!("{dir}/prepared-schema.graphql")).unwrap(), graphql::to_sdl(&schema));
    assert_eq!(std::fs::read_to_string(format!("{dir}/prepared.json")).expect("prepared.json"), text);
}

/// What each hand-made request of the corpus is answered: nothing a request
/// carries gives an argument a value its type does not have.
#[test]
fn a_request_with_wrong_values_is_refused_as_one_with_wrong_arguments_is() {
    let schema = schema();
    let expected: &[(&str, &str)] = &[
        ("no values at all", "the parameter values are cut short"),
        ("the values cut in their count", "the parameter values are cut short"),
        ("the values cut in their offsets", "the parameter values are cut short"),
        ("one value too few", "the request does not give one value per parameter"),
        ("one value too many", "the request does not give one value per parameter"),
        ("an offset inside the offsets", "a parameter value outside the request's values"),
        ("an offset past the values", "a parameter value outside the request's values"),
        ("an integer that runs past the values", "an argument value outside the heap"),
        ("a string longer than the values", "an argument value outside the heap"),
        ("a string that is not text", "an argument value that is not valid"),
        ("a boolean that is neither", "an argument value that is not valid"),
        ("an enum value that is not one", "an argument value that is not valid"),
        ("a bounded string past its bound", "an argument value that is not valid"),
        ("a required parameter without a value", "a required parameter has no value"),
        ("null for a parameter declared non-null", "null for a parameter that is not nullable"),
        ("an input object that is not one", "an argument value that is not valid"),
        ("a list that is not one", "an argument value that is not valid"),
        ("a parameter with flags that mean nothing", "a parameter the service cannot read"),
        ("a default outside the heap", "a parameter the service cannot read"),
        ("a mutation whose second field has no value", "a required parameter has no value"),
        ("a query without parameters followed by values", "the size does not match the header"),
        ("arguments out of order", "arguments out of order or given twice"),
        ("an argument given twice", "arguments out of order or given twice"),
        ("an input object with a member its type does not have", "an argument value with fields its type does not have"),
        ("a costly query", "the query costs more than this service allows"),
    ];
    for raw in RAW {
        let case = CASES.iter().find(|c| c.name == raw.case).unwrap();
        let query = Query::prepare(&schema, case.text, None, &variables(case.bound), None).unwrap();
        let mut body = query.request(&schema, &variables(case.calls[0].0), None).unwrap();
        (raw.change)(&query, &mut body);
        let root = Root::default();
        let reply = answer_with_mutation(&root, &Mutation { root: &root }, &body, &raw_limits(raw.name));
        // Whatever was refused, nothing ran.
        if reply[0] != 0 {
            assert_eq!(root.counter.get(), 0, "{}: nothing ran", raw.name);
            assert!(root.names.borrow().is_empty(), "{}: nothing ran", raw.name);
        }
        match raw.name {
            // Unused bytes are not looked at, as in a query's heap.
            "bytes after the values that no parameter uses" => assert_eq!(reply[0], 0, "{}", raw.name),
            // Units that are not a query of this service are, to a request
            // that says what it expects, a query for other definitions.
            // (And a client is told that before it is told of a limit: it
            // must compile again whatever else is true of its query.)
            "another signature"
            | "an argument that names a parameter the query does not have"
            | "a costly query compiled for other definitions" => assert_eq!(reply, [2], "{}", raw.name),
            name => {
                let why = expected.iter().find(|(n, _)| *n == name).unwrap_or_else(|| panic!("{name}: {reply:?}")).1;
                assert_eq!(reason(&reply), why, "{name}");
            }
        }
    }
    // More values than 16-bit offsets address (too many bytes to record in
    // the corpus): refused whole, whatever the offsets say.
    let lists = prepare(&schema, CASES[3].text);
    let mut body = lists.request(&schema, &variables(CASES[3].calls[0].0), None).unwrap();
    let most = 8 + lists.pql.len() + 0xFFFF;
    body.resize(most, 0);
    assert_eq!(ask(&body, &Limits::default())[0], 0, "65535 bytes of values");
    body.push(0);
    assert_eq!(reason(&ask(&body, &Limits::default())), "the parameter values are larger than a request can carry");
    // The same wrong value in the query itself is refused in the same words.
    let page = prepare(&schema, CASES[6].text);
    let mut body = page.request(&schema, &variables(r#"{"first": 3}"#), None).unwrap();
    body.pop();
    let by_parameter = reason(&ask(&body, &Limits::default()));
    let inline = Query::new(&schema, "{ page(first: 300) { nodes { id } } }", None, &Variables::new(), None).unwrap();
    let mut body = request(&inline).unwrap();
    body.pop();
    // (Cut, its size no longer matches its header: put the header right.)
    let heap = u16::from_le_bytes([body[14], body[15]]) - 1;
    body[14..16].copy_from_slice(&heap.to_le_bytes());
    assert_eq!(reason(&ask(&body, &Limits::default())), by_parameter);
}

// ── What a prepared query is ────────────────────────────────────────────────

#[test]
fn a_query_without_parameters_prepares_to_the_query_it_always_was() {
    let schema = schema();
    for text in [
        "{ item(id: 3) { id name } count }",
        "{ page(first: 2, after: \"c1\") { nodes { id } } }",
        "mutation { bump(by: 2) }",
        "{ items(filter: {min: 1, tags: [\"t0\"]}) { id } }",
    ] {
        let plain = Query::new(&schema, text, None, &Variables::new(), None).unwrap();
        let prepared = prepare(&schema, text);
        assert_eq!(prepared, plain, "{text}");
        assert_eq!(prepared.pql[3], 0);
        assert!(prepared.parameters.is_empty());
        assert_eq!(prepared.request(&schema, &Variables::new(), None).unwrap(), request(&plain).unwrap());
    }
    // Variables that are all given a value when it is prepared: the same.
    let text = "query($id: Int!, $n: Int = 2) { item(id: $id) { id } page(first: $n) { nodes { id } } }";
    let given = variables(r#"{"id": 5, "n": 4}"#);
    assert_eq!(Query::prepare(&schema, text, None, &given, None).unwrap(), Query::new(&schema, text, None, &given, None).unwrap());
}

#[test]
fn the_bytes_of_a_prepared_query() {
    let schema = schema();
    let query = prepare(&schema, "query($first: Int = 2, $after: String, $id: Int!) { page(first: $first, after: $after) { nodes { id } } item(id: $id) { id } }");
    let units = usize::from(u16::from_le_bytes([query.pql[4], query.pql[5]]));
    let heap = usize::from(u16::from_le_bytes([query.pql[6], query.pql[7]]));
    assert_eq!(&query.pql[..4], [b'p', 1, 0, 3], "the header says how many parameters");
    assert_eq!(query.pql.len(), 8 + 2 * units + 4 * 3 + heap);
    let unit = |i: usize| u16::from_le_bytes([query.pql[8 + 2 * i], query.pql[9 + 2 * i]]);
    // page: the field, its selection length, then `first` and `after`.
    assert_eq!(unit(2), 3 << 8, "argument 0, the value of parameter 0");
    assert_eq!(unit(3), 0x8000 | 1 << 10 | 3 << 8 | 1, "argument 1, last, the value of parameter 1");
    // The table: flags and the heap offset of the default.
    let table: Vec<u16> = (units..units + 6).map(unit).collect();
    assert_eq!(table, [2, 0, 0, 0, 1, 0], "a default at heap offset 0; nullable; required");
    assert_eq!(&query.pql[query.pql.len() - heap..], 2i32.to_le_bytes(), "the default, as an argument value is in the heap");
    // The values of a request: a count, an offset each, the values.
    let values = query.values(&schema, &variables(r#"{"after": "c1", "id": 9}"#), None).unwrap();
    assert_eq!(values, [3, 0, 0, 0, 8, 0, 12, 0, 2, 0, b'c', b'1', 9, 0, 0, 0]);
    let values = query.values(&schema, &variables(r#"{"first": null, "id": 9}"#), None).unwrap();
    assert_eq!(values, [3, 0, 1, 0, 0, 0, 8, 0, 9, 0, 0, 0]);
    // The typed way to the same bytes.
    let mut typed = Values::new(3);
    typed.option::<i32>(None);
    typed.option(Some(&String::from("c1")));
    typed.value(&9u32);
    assert_eq!(typed.finish().unwrap(), query.values(&schema, &variables(r#"{"after": "c1", "id": 9}"#), None).unwrap());
    // The signature is that of the fields: the same query with its values in it has it.
    let inline = Query::new(&schema, "{ page(first: 3) { nodes { id } } item(id: 1) { id } }", None, &Variables::new(), None).unwrap();
    assert_eq!(inline.signature, query.signature);
}

#[test]
fn why_a_query_cannot_be_prepared() {
    let schema = schema();
    let why = |text: &str| Query::prepare(&schema, text, None, &Variables::new(), None).unwrap_err().message;
    assert_eq!(
        why("query($a: Int!) { sum(values: [$a, 2]) }"),
        "Variable \"$a\" is inside a list or an input object: a parameter is a whole argument value. Give it a value when the query is prepared, or pass the whole argument as one variable."
    );
    assert_eq!(
        why("query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }"),
        "Variable \"$more\" decides what is selected, and so the type of the answer: it cannot be a parameter. Give it a value when the query is prepared."
    );
    assert_eq!(
        why("query($id: String!) { item(id: $id) { id } }"),
        "Variable \"$id\" is declared \"String\" and argument \"id\" of field \"item\" takes \"Int\"."
    );
    assert_eq!(
        why("query($id: Int) { item(id: $id) { id } }"),
        "Variable \"$id\" may be null and argument \"id\" of field \"item\" is required: declare it \"Int!\" or give it a default."
    );
    assert_eq!(
        why("query($n: Int!) { pair(a: $n, b: $n) item(id: $n) { id } }"),
        "Variable \"$n\" is given to arguments of different types (\"a\" and \"id\"): a parameter has one."
    );
    assert_eq!(why("query($a: Int!) { pair(a: $a, b: $b) }"), "Variable \"$b\" is not defined.");
    // More parameters than a query can number.
    let many: String = (0..256).map(|i| format!("$v{i}: Int!")).collect::<Vec<_>>().join(", ");
    let fields: String = (0..256).map(|i| format!("f{i}: pair(a: $v{i}, b: 1)")).collect::<Vec<_>>().join(" ");
    assert_eq!(why(&format!("query({many}) {{ {fields} }}")), "The query has more parameters than a query can have (255).");
    // Values a request cannot carry.
    let query = prepare(&schema, "query($s: String!) { text(s: $s) }");
    let long = format!(r#"{{"s": "{}"}}"#, "x".repeat(70_000));
    assert_eq!(query.request(&schema, &variables(&long), None).unwrap_err(), "the parameter values are larger than a request can carry");
    assert_eq!(query.request(&schema, &Variables::new(), None).unwrap_err(), "Variable \"$s\" is required.");
    assert_eq!(query.request(&schema, &variables(r#"{"s": null}"#), None).unwrap_err(), "Variable \"$s\" cannot be null.");
    assert_eq!(query.request(&schema, &variables(r#"{"s": 5}"#), None).unwrap_err(), "Variable \"$s\" has an invalid value: 5");
}

#[test]
fn a_prepared_query_as_text_names_its_parameters_again() {
    let schema = schema();
    let text = "query($first: Int = 2, $after: String, $f: Filter = {min: 1, tags: [\"t0\"], color: RED}, $id: Int!) {\n  page(first: $first, after: $after) {\n    nodes {\n      id\n    }\n  }\n  items(filter: $f) {\n    id\n  }\n  item(id: $id) {\n    id\n  }\n}";
    let query = prepare(&schema, text);
    assert_eq!(to_graphql(&schema, &query, None).unwrap(), text);
    // Without the names (a query kept as bytes): numbered ones.
    let mut bytes_only = query.clone();
    bytes_only.parameters.clear();
    let numbered = to_graphql(&schema, &bytes_only, None).unwrap();
    assert!(numbered.starts_with("query($p0: Int = 2, $p1: String, $p2: Filter = {min: 1, tags: [\"t0\"], color: RED}, $p3: Int!) {"), "{numbered}");
    assert_eq!(prepare(&schema, &numbered).pql, query.pql);
    // A mutation.
    let mutation = prepare(&schema, "mutation($by: Int!) { bump(by: $by) }");
    assert_eq!(to_graphql(&schema, &mutation, None).unwrap(), "mutation($by: Int!) {\n  bump(by: $by)\n}");
    // Bytes that are not a prepared query are an error, not a panic.
    let mut bad = query.clone();
    let units = usize::from(u16::from_le_bytes([bad.pql[4], bad.pql[5]]));
    bad.pql[8 + 2 * units] = 0xff;
    assert!(to_graphql(&schema, &bad, None).is_err());
    for cut in 0..query.pql.len() {
        let mut short = query.clone();
        short.pql.truncate(cut);
        assert!(to_graphql(&schema, &short, None).is_err(), "cut at {cut}");
    }
}

// A service whose field takes another type than the one the query was
// prepared for.
struct Changed;
#[psio::graphql_object(name = "Query")]
impl Changed {
    #[allow(clippy::too_many_arguments, clippy::many_single_char_names)]
    fn ints(&self, a: u8, b: i8, c: u16, d: i16, e: u32, f: i32, g: u64, h: u64) -> String {
        format!("{a} {b} {c} {d} {e} {f} {g} {h}")
    }
    fn floats(&self, x: f32, y: f64) -> f64 {
        f64::from(x) + y
    }
    /// It took a `bool`.
    fn flag(&self, on: u8) -> bool {
        on != 0
    }
}

#[test]
fn a_prepared_query_is_not_run_against_other_definitions() {
    let schema = schema();
    // `flag(on: Boolean!)` became `flag(on: Int!)`: one byte either way.
    let flag = prepare(&schema, "query($on: Boolean!) { flag(on: $on) }");
    let body = flag.request(&schema, &variables(r#"{"on": true}"#), None).unwrap();
    assert_eq!(graphql::service::answer(&Changed, &body, &Limits::default()), [2]);
    // `ints(.., h: Int64!)` became `h: UInt64!`: eight bytes either way.
    let ints = prepare(&schema, CASES[0].text);
    let body = ints.request(&schema, &variables(CASES[0].calls[0].0), None).unwrap();
    assert_eq!(graphql::service::answer(&Changed, &body, &Limits::default()), [2]);
    // A field that did not change is answered.
    let floats = prepare(&schema, "query($x: Float!, $y: Float!) { floats(x: $x, y: $y) }");
    let body = floats.request(&schema, &variables(r#"{"x": 1, "y": 2}"#), None).unwrap();
    assert_eq!(floats.response_json(&schema, None, &graphql::service::answer(&Changed, &body, &Limits::default())).unwrap(), r#"{"data":{"floats":3}}"#);
    // Prepared again from the service's schema, the query runs.
    let theirs = graphql::schema_of::<Changed>().unwrap();
    let flag = Query::prepare(&theirs, "query($on: Int!) { flag(on: $on) }", None, &Variables::new(), None).unwrap();
    let body = flag.request(&theirs, &variables(r#"{"on": 1}"#), None).unwrap();
    assert_eq!(flag.response_json(&theirs, None, &graphql::service::answer(&Changed, &body, &Limits::default())).unwrap(), r#"{"data":{"flag":true}}"#);
}

#[test]
fn a_page_size_given_as_a_parameter_costs_what_the_request_asks() {
    let schema = schema();
    let page = prepare(&schema, "query($first: Int = 2, $last: Int) { page(first: $first) { nodes { id name } } }");
    let limits = Limits { max_complexity: Some(40), ..Limits::default() };
    let costly = |vars: &str| {
        let reply = ask(&page.request(&schema, &variables(vars), None).unwrap(), &limits);
        reply[0] == 1 && reason(&reply) == "the query costs more than this service allows"
    };
    assert!(!costly("{}"), "the default of 2");
    assert!(!costly(r#"{"first": 5}"#));
    assert!(costly(r#"{"first": 50}"#));
    assert!(costly(r#"{"first": 2147483647}"#));
    // Null: the list's assumed size (10), as for a query that says `first: null`.
    assert!(!costly(r#"{"first": null}"#));
    let inline = |text: &str| {
        let query = Query::new(&schema, text, None, &Variables::new(), None).unwrap();
        ask(&request(&query).unwrap(), &limits)[0] == 1
    };
    assert!(!inline("{ page(first: 5) { nodes { id name } } }"));
    assert!(inline("{ page(first: 50) { nodes { id name } } }"));
    // Whatever is asked, the resolver's own cap holds.
    let reply = ask(&page.request(&schema, &variables(r#"{"first": 1000}"#), None).unwrap(), &Limits::default());
    let json = page.response_json(&schema, None, &reply).unwrap();
    assert_eq!(json.matches("\"id\"").count(), PAGE_CAP as usize, "{json}");
    // And the size limit is on what this request's values produce.
    let small = Limits { max_response_bytes: 120, ..Limits::default() };
    assert_eq!(ask(&page.request(&schema, &variables(r#"{"first": 1}"#), None).unwrap(), &small)[0], 0);
    assert_eq!(
        reason(&ask(&page.request(&schema, &variables(r#"{"first": 5}"#), None).unwrap(), &small)),
        "the response is larger than this service allows"
    );
}

// ── Typed use ───────────────────────────────────────────────────────────────

#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct NodeAnswer {
    id: u32,
    name: String,
    note: Option<String>,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct EdgeAnswer {
    cursor: String,
    node: NodeAnswer,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct PageInfoAnswer {
    has_next_page: bool,
    end_cursor: Option<String>,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct PageAnswer {
    edges: Vec<EdgeAnswer>,
    page_info: PageInfoAnswer,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct MaybeAnswer {
    id: u32,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct TypedAnswer {
    page: PageAnswer,
    maybe: Option<MaybeAnswer>,
}

/// A struct that mirrors what a query selects decodes its answer: the
/// answer is the PSSZ of that type.
#[test]
fn an_answer_decodes_into_a_struct_that_mirrors_the_selection() {
    let schema = schema();
    let query = prepare(
        &schema,
        "query($first: Int = 2, $after: String, $fail: Boolean!) {
           page(first: $first, after: $after) { edges { cursor node { id name note } } pageInfo { hasNextPage endCursor } }
           maybe(fail: $fail) { id }
         }",
    );
    let call = |first: Option<i32>, after: Option<&str>, fail: bool| {
        let mut values = Values::new(3);
        values.option(first.as_ref());
        values.option(after.map(String::from).as_ref());
        values.value(&fail);
        let body = prepared::request(query.signature, &query.pql, &values.finish().unwrap());
        prepared::read::<TypedAnswer>(&ask(&body, &Limits::default())).unwrap()
    };
    let Answer::Data { data: Some(data), errors } = call(None, None, false) else { panic!("refused") };
    assert!(errors.is_empty());
    assert_eq!(data.page.edges.len(), 2);
    assert_eq!(data.page.edges[1], EdgeAnswer { cursor: "c1".into(), node: NodeAnswer { id: 1, name: "item 1".into(), note: Some("note 1".into()) } });
    assert_eq!(data.page.page_info, PageInfoAnswer { has_next_page: true, end_cursor: Some("c1".into()) });
    assert_eq!(data.maybe, Some(MaybeAnswer { id: 7 }));
    // A field error: the field is `None`, the error says why and where.
    let Answer::Data { data: Some(data), errors } = call(Some(1), Some("c3"), true) else { panic!("refused") };
    assert_eq!(data.page.edges[0].node.id, 4);
    assert_eq!(data.page.edges[0].node.note, None);
    assert_eq!(data.maybe, None);
    assert_eq!(errors.len(), 1);
    assert_eq!(errors[0].message, "it failed");
    // A refusal, and a service with other definitions.
    let mut values = Values::new(3);
    values.nothing();
    values.nothing();
    values.nothing();
    let body = prepared::request(query.signature, &query.pql, &values.finish().unwrap());
    assert_eq!(prepared::read::<TypedAnswer>(&ask(&body, &Limits::default())).unwrap(), Answer::Refused("a required parameter has no value".into()));
    let mut values = Values::new(3);
    values.nothing();
    values.nothing();
    values.value(&false);
    let body = prepared::request(query.signature ^ 1, &query.pql, &values.finish().unwrap());
    assert_eq!(prepared::read::<TypedAnswer>(&ask(&body, &Limits::default())).unwrap(), Answer::OtherDefinitions);
    // Values that are not one per parameter are not sent.
    let mut values = Values::new(3);
    values.value(&false);
    assert!(values.finish().is_err());
    assert!(prepared::read::<TypedAnswer>(&[]).is_err());
    assert!(prepared::read::<TypedAnswer>(&[0, 9, 0, 0, 0]).is_err());
    assert!(prepared::read::<TypedAnswer>(&[3]).is_err());
}

// ── Hardening ───────────────────────────────────────────────────────────────

/// xorshift: the same requests every run.
struct Rng(u64);
impl Rng {
    fn next(&mut self, n: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 % n as u64) as usize
    }
}

/// Every prefix of every request, every byte of the values changed, and
/// random values: the service answers or refuses, it never panics, never
/// reads outside the request, and a mutation that is refused has run
/// nothing.
#[test]
fn no_values_make_the_service_misbehave() {
    let schema = schema();
    let mut rng = Rng(0x9e37_79b9_7f4a_7c15);
    let (mut answered, mut refused) = (0u32, 0u32);
    let mut check = |body: &[u8], what: &str| {
        let root = Root::default();
        let reply = answer_with_mutation(&root, &Mutation { root: &root }, body, &Limits::default());
        match reply.first() {
            Some(0) => answered += 1,
            Some(1 | 2) => {
                assert_eq!(root.counter.get(), 0, "{what}: a refused mutation ran");
                assert!(root.names.borrow().is_empty(), "{what}: a refused mutation ran");
                refused += 1;
            }
            _ => panic!("{what}: not an answer"),
        }
        // A string an answer holds was checked to be text on the way in.
        if reply.first() == Some(&0) {
            let length = u32::from_le_bytes(reply[1..5].try_into().unwrap()) as usize;
            assert!(5 + length <= reply.len(), "{what}");
        }
    };
    for case in CASES.iter().filter(|c| !c.calls.is_empty()) {
        let query = Query::prepare(&schema, case.text, None, &variables(case.bound), None).unwrap();
        let Ok(body) = query.request(&schema, &variables(case.calls[0].0), None) else { continue };
        let at = values_at(&query);
        for cut in 0..body.len() {
            check(&body[..cut], &format!("{} cut at {cut}", case.name));
        }
        for i in at..body.len() {
            for value in [0u8, 1, 2, 0x7f, 0x80, 0xff] {
                let mut changed = body.clone();
                changed[i] = value;
                check(&changed, &format!("{} byte {i} = {value}", case.name));
            }
        }
        // The parameter table and the units that name parameters.
        for i in 8..at {
            let mut changed = body.clone();
            changed[i] ^= 1 << rng.next(8);
            check(&changed, &format!("{} query byte {i}", case.name));
        }
        for round in 0..400 {
            let mut changed = body[..at].to_vec();
            let length = rng.next(64);
            changed.extend((0..length).map(|_| rng.next(256) as u8));
            if round % 2 == 0 && length >= 2 {
                // A count that is right, so that the offsets are looked at.
                changed[at] = query.parameters.len() as u8;
                changed[at + 1] = 0;
            }
            check(&changed, &format!("{} random values {round}", case.name));
        }
    }
    assert!(answered > 500 && refused > 5000, "{answered} answered, {refused} refused");
}

/// The values are the request's own: a value cannot be read from the
/// query's heap through a parameter, nor from the values through the heap.
#[test]
fn a_value_is_read_from_where_it_belongs() {
    let schema = schema();
    // `$s` given an offset that, were it a heap offset, would be the default of `$t`.
    let query = prepare(&schema, "query($s: String!, $t: String = \"in the heap\") { a: text(s: $s) b: text(s: $t) }");
    let good = query.request(&schema, &variables(r#"{"s": "mine"}"#), None).unwrap();
    assert_eq!(query.response_json(&schema, None, &ask(&good, &Limits::default())).unwrap(), r#"{"data":{"a":"<mine>","b":"<in the heap>"}}"#);
    let at = values_at(&query);
    for offset in 0..=0xFFFFu16 {
        let mut body = good.clone();
        body[at + 2..at + 4].copy_from_slice(&offset.to_le_bytes());
        let reply = ask(&body, &Limits::default());
        if reply[0] == 0 {
            // Only bytes of the values were read: the default is not among them.
            let json = query.response_json(&schema, None, &reply).unwrap();
            assert!(!json[..json.find("\"b\"").unwrap()].contains("in the heap"), "offset {offset}: {json}");
            assert!(usize::from(offset) >= 2 + 2 * 2 && usize::from(offset) <= body.len() - at, "offset {offset}");
        }
    }
    // An argument value in the heap that would run on into the values is
    // refused as it was when nothing followed the heap.
    let inline = Query::new(&schema, "{ text(s: \"abc\") }", None, &Variables::new(), None).unwrap();
    let mut body = request(&inline).unwrap();
    let heap_at = body.len() - 5;
    body[heap_at] = 9;
    let alone = reason(&ask(&body, &Limits::default()));
    let mixed = prepare(&schema, "query($t: String!) { a: text(s: \"abc\") b: text(s: $t) }");
    let mut body = mixed.request(&schema, &variables(r#"{"t": "0123456789"}"#), None).unwrap();
    let heap_at = 8 + mixed.pql.len() - 5;
    assert_eq!(&body[heap_at..heap_at + 5], [3, 0, b'a', b'b', b'c']);
    body[heap_at] = 9;
    assert_eq!(reason(&ask(&body, &Limits::default())), alone);
}

// ── Generated modules ───────────────────────────────────────────────────────

#[test]
fn the_generator_says_what_it_cannot_type() {
    use psio::graphql::codegen::{rust_module, Options};
    let schema = schema();
    let none = Variables::new();
    let module = |text: &str, options: &Options| rust_module(&schema, text, None, &none, options);
    // A record or an enum has no Rust type until one is named.
    let error = module("query($f: Filter!) { filtered(filter: $f) }", &Options::default()).unwrap_err();
    assert!(error.starts_with("the scalar \"Filter\" has no Rust type this generator knows"), "{error}");
    let options = Options { scalars: &[("Filter", "crate::Filter")], ..Options::default() };
    let text = module("query($f: Filter!, $type: Int = 3) { filtered(filter: $f) pair(a: $type, b: 1) hasIt: flag(on: true) }", &options).unwrap();
    assert!(text.contains("pub f: crate::Filter,"), "{text}");
    // A default makes a parameter optional; a keyword is a raw identifier;
    // a response key is a field name.
    assert!(text.contains("pub r#type: ::core::option::Option<i32>,"), "{text}");
    assert!(text.contains("pub has_it: bool,"), "{text}");
    assert!(text.contains("pub const PARAMETERS: usize = 2;"), "{text}");
    // An enum without a named type is its integer.
    let text = module("query($c: Color!) { color(c: $c) }", &Options::default()).unwrap();
    assert!(text.contains("pub c: u8,") && text.contains("pub color: u8,"), "{text}");
    // Two response keys that would be one field.
    let error = module("{ a_b: count aB: count }", &Options::default()).unwrap_err();
    assert!(error.contains("two fields the name `a_b`"), "{error}");
    // A text that does not prepare is the compiler's error.
    assert!(module("{ nope }", &Options::default()).unwrap_err().contains("Cannot query field"));
}

// ── Timings ─────────────────────────────────────────────────────────────────

/// Timings, not a check:
/// `cargo test --release -p psio --test graphql_prepared -- --ignored --nocapture`.
#[test]
#[ignore]
fn timings() {
    fn ns_per_call(mut f: impl FnMut()) -> f64 {
        let mut best = f64::MAX;
        for _ in 0..7 {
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
    let schema = schema();
    let limits = Limits::default();
    let costed = Limits { max_complexity: Some(1_000_000), ..Limits::default() };
    let root = Root::default();
    let mutation = Mutation { root: &root };
    println!("{:<34} | {:>10} {:>10} {:>7} | {:>10} {:>10} {:>10}", "query", "inline ns", "param ns", "ratio", "compile ns", "request ns", "typed ns");
    for (name, text, vars) in [
        ("a page", CASES[6].text, r#"{"first": 5, "after": "c7"}"#),
        ("eight integers", CASES[0].text, CASES[0].calls[1].0),
        ("scalars and strings", CASES[1].text, CASES[1].calls[0].0),
        ("lists", CASES[3].text, CASES[3].calls[0].0),
        ("an input object", CASES[4].text, CASES[4].calls[1].0),
        ("one item", "query($id: Int!) { item(id: $id) { id name } }", r#"{"id": 300}"#),
    ] {
        let values = variables(vars);
        let prepared = prepare(&schema, text);
        let inline = Query::new(&schema, text, None, &values, None).unwrap();
        let (inline_body, prepared_body) = (request(&inline).unwrap(), prepared.request(&schema, &values, None).unwrap());
        assert_eq!(
            answer_with_mutation(&root, &mutation, &inline_body, &limits),
            answer_with_mutation(&root, &mutation, &prepared_body, &limits)
        );
        // The service: the same query, its values in it or after it.
        let serve = |body: &[u8], limits: &Limits| {
            std::hint::black_box(answer_with_mutation(&root, &mutation, std::hint::black_box(body), limits));
        };
        let (a, b) = (ns_per_call(|| serve(&inline_body, &limits)), ns_per_call(|| serve(&prepared_body, &limits)));
        // The client: compiling the text with the values, against making a
        // request from a prepared query (from JSON-like values; from typed ones).
        let compile = ns_per_call(|| {
            std::hint::black_box(request(&Query::new(&schema, text, None, &values, None).unwrap()).unwrap());
        });
        let make = ns_per_call(|| {
            std::hint::black_box(prepared.request(&schema, &values, None).unwrap());
        });
        let typed = if name == "a page" {
            ns_per_call(|| {
                let mut values = Values::new(2);
                values.option(Some(&5i32));
                values.option(Some("c7"));
                std::hint::black_box(prepared::request(prepared.signature, &prepared.pql, &values.finish().unwrap()));
            })
        } else {
            f64::NAN
        };
        println!("{name:<34} | {a:>10.1} {b:>10.1} {:>7.3} | {compile:>10.1} {make:>10.1} {typed:>10.1}", b / a);
        let (a, b) = (ns_per_call(|| serve(&inline_body, &costed)), ns_per_call(|| serve(&prepared_body, &costed)));
        println!("{:<34} | {a:>10.1} {b:>10.1} {:>7.3} |", "  with a cost limit", b / a);
    }
}

// ── A client that keeps what it compiles ────────────────────────────────────

/// `Client::preparing`: a text is compiled once, and each call sends the
/// kept query and that call's values. The responses are those of a client
/// that compiles each call.
#[test]
fn a_preparing_client_compiles_a_text_once() {
    use psio::graphql::service::{published_schema, Client, Post};
    let (schema_bytes, _) = {
        let schema = schema();
        (schema.to_bytes().unwrap(), 0)
    };
    let _ = published_schema::<Root>;
    let sent: RefCell<Vec<Vec<u8>>> = RefCell::new(Vec::new());
    let post = |what: Post<'_>| -> Result<Vec<u8>, String> {
        Ok(match what {
            Post::Schema => schema_bytes.clone(),
            Post::Query(body) => {
                sent.borrow_mut().push(body.to_vec());
                ask(body, &Limits::default())
            }
        })
    };
    let mut each_call = Client::new();
    let mut preparing = Client::new().preparing();
    let mut calls = 0;
    for case in CASES.iter().filter(|c| !c.calls.is_empty() && c.bound == "{}") {
        for (call, cost) in case.calls.iter().filter(|(_, cost)| *cost == 0) {
            let values = variables(call);
            let expected = each_call.graphql(case.text, &values, None, post).unwrap();
            let inline = sent.borrow_mut().pop();
            let got = preparing.graphql(case.text, &values, None, post).unwrap();
            assert_eq!(got, expected, "{} {call}", case.name);
            // Sent with its values after it, when it has parameters and
            // the values are ones a request can carry.
            if let (Some(inline), Some(prepared)) = (inline, sent.borrow_mut().pop()) {
                let parameters = prepared[8 + 3];
                assert_eq!(parameters != 0, inline != prepared, "{} {call}", case.name);
            }
            let _ = cost;
            calls += 1;
        }
    }
    assert!(calls > 40, "{calls} calls");
    // One kept query per text that prepares, however many calls.
    assert_eq!(preparing.prepared_count(), 15);
    // A text that cannot be prepared is compiled per call, as before.
    let text = "query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }";
    assert_eq!(preparing.graphql(text, &variables(r#"{"more": true}"#), None, post).unwrap(), r#"{"data":{"item":{"id":1,"name":"item 1"}}}"#);
    assert_eq!(preparing.graphql(text, &variables(r#"{"more": false}"#), None, post).unwrap(), r#"{"data":{"item":{"id":1}}}"#);
    assert_eq!(preparing.prepared_count(), 15);
}

#[test]
fn a_query_with_parameters_has_no_request_without_their_values() {
    let schema = schema();
    let prepared = prepare(&schema, "query($id: Int!) { item(id: $id) { id } }");
    assert_eq!(request(&prepared).unwrap_err(), "the query has parameters: a request needs their values");
    // The bytes alone say so, whatever is known of the parameters.
    let bare = Query { parameters: Vec::new(), ..prepared.clone() };
    assert_eq!(request(&bare).unwrap_err(), graphql::compile::NEEDS_VALUES);
    assert_eq!(bare.request(&schema, &Variables::new(), None).unwrap_err(), graphql::compile::NEEDS_VALUES);
    let plain = Query::new(&schema, "{ count }", None, &Variables::new(), None).unwrap();
    assert_eq!(request(&plain).unwrap().len(), 8 + plain.pql.len());
}

#[test]
fn only_the_answer_2_is_the_answer_2() {
    let schema = schema();
    let query = Query::new(&schema, "{ count }", None, &Variables::new(), None).unwrap();
    assert!(query.response_json(&schema, None, &[2]).unwrap().contains("other definitions"));
    assert!(query.response_json(&schema, None, &[2, 0]).is_err());
    assert!(query.response_json(&schema, None, b"\x02xy").is_err());
}

#[test]
fn a_member_its_type_does_not_have_is_not_sent() {
    let schema = schema();
    let refused = |text: &str, values: &str| Query::new(&schema, text, None, &variables(values), None).unwrap_err().message;
    let limit = "Argument \"filter\" of field \"items\" has a member \"limit\" that its type does not have.";
    assert_eq!(refused("{ items(filter: {min: 1, tags: [], limit: 5}) { id } }", "{}"), limit);
    assert_eq!(refused("query($f: Filter!) { items(filter: $f) { id } }", r#"{"f": {"min": 1, "tags": [], "limit": 5}}"#), limit);
    assert_eq!(refused("query($n: Int!) { items(filter: {min: 1, tags: [], limit: $n}) { id } }", r#"{"n": 5}"#), limit);
    // The first, in the order the value lists its members.
    assert_eq!(
        refused("{ items(filter: {b: 1, min: 1, a: 2, tags: []}) { id } }", "{}"),
        "Argument \"filter\" of field \"items\" has a member \"b\" that its type does not have."
    );
    let prepared = prepare(&schema, "query($f: Filter!) { items(filter: $f) { id } }");
    assert_eq!(
        prepared.request(&schema, &variables(r#"{"f": {"min": 1, "tags": [], "limit": 5}}"#), None).unwrap_err(),
        "Variable \"$f\" has a member \"limit\" that its type does not have."
    );
}

// ── The same answers from the C++ service ───────────────────────────────────
//
// cpp/tests/graphql_pql_differential_tests.cpp has this service written
// again in C++. Both tests make, from every request of the corpus, the same
// seeded mutants, answer each under three sets of limits, and require one
// digest of the answers per request (`fixtures/pql_differential.tsv`,
// written here). The C++ test also requires the corpus's recorded answers.
//
// A field's signature is a constant of each service's own code, so a
// request goes to each service with that service's signature for the query
// it was made from; everything after the signature is the same bytes.
//
//   PSIO_PQL_DIFF_DUMP=<file>   writes every request and answer, to compare
//                               with the C++ test's dump

struct Xorshift(u64);
impl Xorshift {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
}

const MUTANTS: usize = 48;

/// Mutant `j` of `body` (a request after its signature), and what to change
/// of the signature. The C++ test's `mutant`, step for step.
fn mutant(rng: &mut Xorshift, body: &[u8], j: usize) -> (Vec<u8>, u64) {
    let mut m = body.to_vec();
    if j == 0 {
        return (m, 0);
    }
    if j == 1 {
        return (m, 1u64 << (rng.next() % 64));
    }
    let kind = rng.next() % 8;
    let n = m.len();
    if n == 0 {
        return (m, 0);
    }
    match kind {
        0..=3 => {
            for _ in 0..1 + rng.next() % 3 {
                let pos = (rng.next() % n as u64) as usize;
                m[pos] = rng.next() as u8;
            }
        }
        4 => {
            let pos = (rng.next() % n as u64) as usize;
            m[pos] ^= 1 << (rng.next() % 8);
        }
        5 => m.truncate((rng.next() % n as u64) as usize),
        6 => {
            for _ in 0..1 + rng.next() % 4 {
                m.push(rng.next() as u8);
            }
        }
        _ if n >= 12 => {
            let p = 8 + 2 * (rng.next() % ((n as u64 - 8) / 2 - 1)) as usize;
            m.swap(p, p + 2);
            m.swap(p + 1, p + 3);
        }
        _ => (),
    }
    (m, 0)
}

#[test]
fn mutated_requests_are_answered_as_the_cpp_service_answers_them() {
    let corpus: serde_json::Value = serde_json::from_str(
        &std::fs::read_to_string(concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/prepared.json")).unwrap(),
    )
    .unwrap();
    let unhex = |text: &str| -> Vec<u8> { (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).unwrap()).collect() };
    // The requests of the corpus, in its order: (name, request).
    let mut bases: Vec<(String, Vec<u8>)> = Vec::new();
    for query in corpus["queries"].as_array().unwrap() {
        let Some(calls) = query["calls"].as_array() else { continue };
        for (index, call) in calls.iter().enumerate() {
            if let Some(request) = call["request"].as_str() {
                bases.push((format!("{} #{index}", query["name"].as_str().unwrap()), unhex(request)));
            }
        }
    }
    for row in corpus["requests"].as_array().unwrap() {
        bases.push((format!("raw: {}", row["name"].as_str().unwrap()), unhex(row["request"].as_str().unwrap())));
    }
    let limits = [
        Limits::default(),
        Limits { max_complexity: Some(40), ..Limits::default() },
        Limits { max_response_bytes: 64, ..Limits::default() },
    ];
    let mut dump = std::env::var_os("PSIO_PQL_DIFF_DUMP").map(|path| std::fs::File::create(path).unwrap());
    let mut summary = String::new();
    let mut total = 0;
    for (index, (name, request)) in bases.iter().enumerate() {
        let (signature, body) = (u64::from_le_bytes(request[..8].try_into().unwrap()), &request[8..]);
        let mut rng = Xorshift(0x9E37_79B9_7F4A_7C15 ^ (index as u64 + 1).wrapping_mul(0x0000_0100_0000_01b3));
        let mut digest = 0xcbf2_9ce4_8422_2325u64;
        let (mut data, mut refused, mut other) = (0, 0, 0);
        for j in 0..MUTANTS {
            let (mutated, delta) = mutant(&mut rng, body, j);
            let mut sent = (signature ^ delta).to_le_bytes().to_vec();
            sent.extend_from_slice(&mutated);
            for (l, limits) in limits.iter().enumerate() {
                let answer = ask(&sent, limits);
                for byte in (answer.len() as u32).to_le_bytes().iter().chain(&answer) {
                    digest = (digest ^ u64::from(*byte)).wrapping_mul(0x0000_0100_0000_01b3);
                }
                match answer[0] {
                    0 => data += 1,
                    1 => refused += 1,
                    _ => other += 1,
                }
                total += 1;
                if let Some(dump) = dump.as_mut() {
                    use std::io::Write;
                    writeln!(dump, "{name} #{j} /{l}\t{}\t{}", hex(&mutated), hex(&answer)).unwrap();
                }
            }
        }
        summary.push_str(&format!("{name}\t{data}\t{refused}\t{other}\t{digest:016x}\n"));
    }
    assert!(total > 9000, "{total} answers");
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/pql_differential.tsv");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(path, &summary).unwrap();
    }
    assert_eq!(std::fs::read_to_string(path).expect("fixtures/pql_differential.tsv"), summary);
}
