//! `pql_query!` against the conformance corpus (`conformance/pql/prepared.json`):
//! the constant is the recorded query, the typed variables make the recorded
//! requests, and the generated structs decode the recorded answers.

use psio::graphql::prepared::Answer;

/// The types of the corpus service's scalars that are not built in.
#[derive(Clone, Copy, Debug, PartialEq, psio::PsszPack, psio::PsszUnpack)]
#[repr(u8)]
pub enum Color {
    Red = 0,
    Green = 1,
}

#[derive(Clone, Debug, PartialEq, psio::PsszPack, psio::PsszUnpack)]
pub struct Filter {
    pub min: u32,
    pub tags: Vec<String>,
    pub color: Option<Color>,
}

psio_pql_macros::pql_query! {
    mod ints,
    schema = "../../conformance/pql/prepared-schema.bin",
    query = "query($a: Int!, $b: Int!, $c: Int!, $d: Int!, $e: Int!, $f: Int!, $g: UInt64!, $h: Int64!) {\n  ints(a: $a, b: $b, c: $c, d: $d, e: $e, f: $f, g: $g, h: $h)\n}",
}

psio_pql_macros::pql_query! {
    mod scalars,
    schema = "../../conformance/pql/prepared-schema.bin",
    scalars(Color = crate::Color),
    query = "query($x: Float!, $y: Float!, $on: Boolean!, $s: String!, $t: BoundedString_8!, $c: Color!) {\n  floats(x: $x, y: $y)\n  flag(on: $on)\n  text(s: $s)\n  short(s: $t)\n  color(c: $c)\n}",
}

psio_pql_macros::pql_query! {
    mod defaults,
    schema = "../../conformance/pql/prepared-schema.bin",
    scalars(Color = crate::Color),
    query = "query($n: Int, $s: String = \"dflt\", $c: Color = GREEN, $on: Boolean) {\n  opt(n: $n, s: $s, c: $c, on: $on)\n}",
}

psio_pql_macros::pql_query! {
    mod lists,
    schema = "../../conformance/pql/prepared-schema.bin",
    query = "query($values: [Int!]!, $words: [String!]!, $sep: String) {\n  sum(values: $values)\n  join(words: $words, sep: $sep)\n}",
}

psio_pql_macros::pql_query! {
    mod objects,
    schema = "../../conformance/pql/prepared-schema.bin",
    scalars(Color = crate::Color, Filter = crate::Filter),
    query = "query($f: Filter!, $g: Filter) {\n  items(filter: $f) { id color tags }\n  filtered(filter: $g)\n}",
}

psio_pql_macros::pql_query! {
    mod page,
    schema = "../../conformance/pql/prepared-schema.bin",
    query = "query($first: Int = 2, $after: String) {\n  page(first: $first, after: $after) {\n    edges { cursor node { id name } }\n    pageInfo { hasPreviousPage hasNextPage endCursor }\n  }\n}",
}

psio_pql_macros::pql_query! {
    mod mutation,
    schema = "../../conformance/pql/prepared-schema.bin",
    query = "mutation($by: Int!, $id: Int!, $name: String = \"anon\") {\n  a: bump(by: $by)\n  b: bump(by: $by)\n  rename(id: $id, name: $name)\n}",
}

psio_pql_macros::pql_query! {
    mod mixed,
    schema = "../../conformance/pql/prepared-schema.bin",
    query = "query($fail: Boolean = false, $id: Int!) {\n  item(id: $id) { id name note }\n  maybe(fail: $fail) { id }\n  far: item(id: 400) { id }\n  seven: pair(a: 7, b: 300)\n}",
}

psio_pql_macros::pql_query! {
    mod bound,
    schema = "../../conformance/pql/prepared-schema.bin",
    bound = r#"{"more": true, "tag": "t0"}"#,
    query = "query($more: Boolean!, $id: Int!, $tag: String!) {\n  item(id: $id) { id name @include(if: $more) note @skip(if: $more) }\n  items(filter: {min: 1, tags: [$tag]}) { id }\n}",
}

struct Corpus(serde_json::Value);

fn unhex(text: &str) -> Vec<u8> {
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).unwrap()).collect()
}

impl Corpus {
    fn load() -> Self {
        let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/prepared.json");
        Corpus(serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap())
    }
    fn query(&self, name: &str) -> &serde_json::Value {
        self.0["queries"].as_array().unwrap().iter().find(|q| q["name"] == name).unwrap_or_else(|| panic!("{name}"))
    }
    /// The recorded query bytes and signature of `name`.
    fn check(&self, name: &str, pql: &[u8], signature: u64) {
        let query = self.query(name);
        assert_eq!(pql, unhex(query["query"].as_str().unwrap()), "{name}: the query");
        assert_eq!(signature.to_le_bytes().to_vec(), unhex(query["signature"].as_str().unwrap()), "{name}: the signature");
    }
    /// The recorded request and answer of call `index` of `name`.
    fn call(&self, name: &str, index: usize) -> (Vec<u8>, Vec<u8>) {
        let call = &self.query(name)["calls"][index];
        (unhex(call["request"].as_str().unwrap()), unhex(call["answer"].as_str().unwrap()))
    }
}

fn data<T>(answer: Answer<T>) -> T {
    match answer {
        Answer::Data { data: Some(data), .. } => data,
        _ => panic!("no data"),
    }
}

#[test]
fn the_typed_clients_make_the_recorded_requests_and_read_the_recorded_answers() {
    let corpus = Corpus::load();

    corpus.check("every integer width", ints::PQL, ints::SIGNATURE);
    let (request, answer) = corpus.call("every integer width", 1);
    let all = ints::Variables { a: 255, b: -128, c: 65535, d: -32768, e: 4294967295, f: -2147483648, g: u64::MAX, h: i64::MIN };
    assert_eq!(all.request().unwrap(), request);
    assert_eq!(data(ints::read(&answer).unwrap()).ints, "255 -128 65535 -32768 4294967295 -2147483648 18446744073709551615 -9223372036854775808");

    corpus.check("floats, a boolean, strings and an enum", scalars::PQL, scalars::SIGNATURE);
    let (request, answer) = corpus.call("floats, a boolean, strings and an enum", 0);
    let values = scalars::Variables { x: 1.5, y: 2.25, on: true, s: "hello".into(), t: psio::pssz::BoundedString("12345678".into()), c: Color::Green };
    assert_eq!(values.request().unwrap(), request);
    let read = data(scalars::read(&answer).unwrap());
    assert_eq!((read.floats, read.flag, read.text.as_str(), read.short.as_str(), read.color), (3.75, false, "<hello>", "[12345678]", Color::Green));
    // A value its type does not have is not sent.
    let long = scalars::Variables { t: psio::pssz::BoundedString("123456789".into()), ..values.clone() };
    assert!(long.request().is_err());

    corpus.check("nullable and defaulted", defaults::PQL, defaults::SIGNATURE);
    let (request, answer) = corpus.call("nullable and defaulted", 0);
    assert_eq!(defaults::Variables::default().request().unwrap(), request);
    assert_eq!(data(defaults::read(&answer).unwrap()).opt, "n=None s=Some(\"dflt\") c=Some(Green) on=None");
    let (request, _) = corpus.call("nullable and defaulted", 1);
    let given = defaults::Variables { n: Some(-5), s: Some("given".into()), c: Some(Color::Red), on: Some(true) };
    assert_eq!(given.request().unwrap(), request);

    corpus.check("lists as whole arguments", lists::PQL, lists::SIGNATURE);
    let (request, answer) = corpus.call("lists as whole arguments", 0);
    let values = lists::Variables { values: vec![1, 2, 3], words: vec!["a".into(), "b".into(), "c".into()], sep: Some("-".into()) };
    assert_eq!(values.request().unwrap(), request);
    let read = data(lists::read(&answer).unwrap());
    assert_eq!((read.sum, read.join.as_str()), (6, "a-b-c"));

    corpus.check("input objects as whole arguments", objects::PQL, objects::SIGNATURE);
    let (request, answer) = corpus.call("input objects as whole arguments", 1);
    let values = objects::Variables {
        f: Filter { min: 4, tags: vec!["t0".into(), "t1".into()], color: None },
        g: Some(Filter { min: 9, tags: vec!["a".into(), "b".into()], color: None }),
    };
    assert_eq!(values.request().unwrap(), request);
    let read = data(objects::read(&answer).unwrap());
    assert_eq!(read.items, [objects::DataItems { id: 5, color: Color::Red, tags: vec!["t0".into(), "t1".into()] }]);
    assert_eq!(read.filtered, 11);

    corpus.check("a page by parameters", page::PQL, page::SIGNATURE);
    let (request, answer) = corpus.call("a page by parameters", 2);
    assert_eq!(page::Variables { first: Some(3), after: Some("c2".into()) }.request().unwrap(), request);
    let read = data(page::read(&answer).unwrap());
    assert_eq!(read.page.edges.len(), 3);
    assert_eq!(read.page.edges[0], page::DataPageEdges { cursor: "c3".into(), node: page::DataPageEdgesNode { id: 3, name: "item 3".into() } });
    assert_eq!(read.page.page_info, page::DataPagePageInfo { has_previous_page: true, has_next_page: true, end_cursor: Some("c5".into()) });
    // The request the cost limit refused.
    let (_, answer) = corpus.call("a page by parameters", 6);
    assert_eq!(page::read(&answer).unwrap(), page::Answer::Refused("the query costs more than this service allows".into()));

    corpus.check("a mutation", mutation::PQL, mutation::SIGNATURE);
    let (request, answer) = corpus.call("a mutation", 1);
    assert_eq!(mutation::Variables { by: 300, id: 1, name: None }.request().unwrap(), request);
    let read = data(mutation::read(&answer).unwrap());
    assert_eq!((read.a, read.b, read.rename.as_str()), (300, 600, "1=anon"));

    corpus.check("parameters beside values in the query, and a field error", mixed::PQL, mixed::SIGNATURE);
    let (request, answer) = corpus.call("parameters beside values in the query, and a field error", 1);
    assert_eq!(mixed::Variables { fail: Some(true), id: 4 }.request().unwrap(), request);
    let mixed::Answer::Data { data: Some(read), errors } = mixed::read(&answer).unwrap() else { panic!("refused") };
    assert_eq!(read.item, Some(mixed::DataItem { id: 4, name: "item 4".into(), note: None }));
    assert_eq!((read.maybe, read.far, read.seven), (None, None, 1000));
    assert_eq!(errors.len(), 1);
    assert_eq!(mixed::path(&errors[0]), "maybe");

    corpus.check("a variable given its value when the query is prepared", bound::PQL, bound::SIGNATURE);
    let (request, answer) = corpus.call("a variable given its value when the query is prepared", 0);
    assert_eq!(bound::Variables { id: 4 }.request().unwrap(), request);
    let read = data(bound::read(&answer).unwrap());
    assert_eq!(read.item, Some(bound::DataItem { id: 4, name: "item 4".into() }));
    assert_eq!(read.items.len(), 3);

    // The requests no client writes: each is read as what it is.
    for raw in corpus.0["requests"].as_array().unwrap().iter().filter(|r| r["query"] == "a page by parameters") {
        let answer = unhex(raw["answer"].as_str().unwrap());
        match page::read(&answer).unwrap() {
            Answer::Refused(why) => assert!(raw["response"].as_str().unwrap().contains(&why), "{}", raw["name"]),
            Answer::OtherDefinitions => assert_eq!(answer, [2]),
            Answer::Data { .. } => panic!("{}: answered", raw["name"]),
        }
    }
}

// A union, against the corpus of queries compiled per request
// (`conformance/pql/cases.json`): a prepared query without variables is
// that query.
psio_pql_macros::pql_query! {
    mod search,
    schema = "../../conformance/pql/schema.bin",
    query = r#"{ __typename search(text: "x") { __typename ... on Item { id } ... on Shop { title items { id __typename } } } }"#,
}

psio_pql_macros::pql_query! {
    mod shops,
    schema = "../../conformance/pql/schema.bin",
    query = r#"{ search(text: "y") { ... on Shop { title } } }"#,
}

#[test]
fn a_union_is_an_enum_of_what_is_selected_on_each_member() {
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/cases.json");
    let cases: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap();
    let case = |name: &str| {
        let case = cases.as_array().unwrap().iter().find(|c| c["name"] == name).unwrap();
        (unhex(case["request"].as_str().unwrap()), unhex(case["answer"].as_str().unwrap()))
    };
    let (request, answer) = case("a union and __typename");
    assert_eq!(search::Variables {}.request().unwrap(), request);
    let read = data(search::read(&answer).unwrap());
    assert_eq!(read.typename, "Query");
    assert_eq!(read.search.len(), 3);
    assert_eq!(read.search[0], search::DataSearch::Item(search::DataSearchItem { typename: "Item".into(), id: 1 }));
    let search::DataSearch::Shop(shop) = &read.search[1] else { panic!("a shop") };
    assert_eq!((shop.typename.as_str(), shop.title.as_str()), ("Shop", "x"));
    assert_eq!(shop.items, [search::DataSearchShopItems { id: 2, typename: "Item".into() }]);

    let (request, answer) = case("a union member nothing is selected on");
    assert_eq!(shops::Variables {}.request().unwrap(), request);
    let read = data(shops::read(&answer).unwrap());
    assert_eq!(
        read.search,
        [
            shops::DataSearch::Item(shops::DataSearchItem {}),
            shops::DataSearch::Shop(shops::DataSearchShop { title: "y".into() }),
            shops::DataSearch::Item(shops::DataSearchItem {}),
        ]
    );
}
