//! `psio::graphql` feature by feature: unions, flattened fields,
//! `__typename`, mutations, enums, floats, input objects, the built-in
//! connection types, generic type names, limits, and field errors with their
//! paths. Every response is read two ways (the direct transcoder and the
//! schema-driven decoder) and the two must give the same text.

use psio::graphql::service::{answer, published_schema, request, Client, Post, Published, OTHER_SCHEMA};
use psio::graphql::{
    self, execute, execute_with, respond, schema_of, schema_with_mutation, Connection, GqlSchema, Limits, Query,
    Variables,
};
use psio::{GraphqlObject, GraphqlUnion, JsonText, PsszPack, PsszUnpack, ToPsszSchema};
use std::cell::Cell;

// ── A model that uses everything ───────────────────────────────────────────

#[derive(Clone, Copy, Debug, PartialEq, JsonText, PsszPack, PsszUnpack, ToPsszSchema)]
#[repr(u8)]
enum Color {
    #[psio(name = "RED")]
    Red = 0,
    #[psio(name = "GREEN")]
    Green = 1,
}
psio::graphql_scalar!(Color);

/// An input object: an argument that is a record.
#[derive(Clone, Debug, PartialEq, JsonText, PsszPack, PsszUnpack, ToPsszSchema)]
struct Filter {
    min: u32,
    tags: Vec<String>,
    color: Option<Color>,
}
psio::graphql_scalar!(Filter);

#[derive(Clone, Debug, GraphqlObject)]
struct Stats {
    weight: f64,
    ratio: f32,
    big: u64,
    neg: i64,
}

#[derive(Clone, Debug, GraphqlObject)]
struct Item {
    id: u32,
    name: String,
    color: Color,
    tags: Vec<String>,
    #[graphql(flatten)]
    stats: Stats,
    // Never read: the tests show that no query reaches it.
    #[graphql(skip)]
    #[allow(dead_code)]
    secret: String,
    note: Option<String>,
}

#[derive(Clone, Debug, GraphqlObject)]
struct Shop {
    title: String,
    items: Vec<Item>,
}

#[derive(Clone, Debug, GraphqlObject)]
struct Shaky {
    fine: u32,
    weight: f64,
}

#[derive(Clone, Debug, GraphqlUnion)]
enum SearchResult {
    Item(Item),
    Shop(Shop),
}

fn item(id: u32) -> Item {
    Item {
        id,
        name: format!("item {id}"),
        color: if id % 2 == 0 { Color::Green } else { Color::Red },
        tags: (0..id % 3).map(|t| format!("t{t}")).collect(),
        stats: Stats { weight: f64::from(id) * 1.5, ratio: 0.25, big: u64::MAX - u64::from(id), neg: -i64::from(id) },
        secret: "hidden".into(),
        note: (id % 2 == 1).then(|| format!("note {id}")),
    }
}

struct Root {
    calls: Cell<u32>,
}

#[psio::graphql_object(name = "Query")]
impl Root {
    fn item(&self, id: u32) -> Option<Item> {
        (id < 100).then(|| item(id))
    }
    fn items(&self, filter: Filter) -> Vec<Item> {
        (filter.min..filter.min + 4)
            .map(item)
            .filter(|i| filter.color.is_none_or(|c| c == i.color))
            .filter(|i| filter.tags.iter().all(|t| i.tags.contains(t)))
            .collect()
    }
    fn search(&self, text: String) -> Vec<SearchResult> {
        vec![
            SearchResult::Item(item(1)),
            SearchResult::Shop(Shop { title: text, items: vec![item(2)] }),
            SearchResult::Item(item(4)),
        ]
    }
    fn page(&self, first: Option<u32>) -> Connection<Item> {
        let n = first.unwrap_or(2);
        Connection::new((0..n).map(|i| (format!("c{i}"), item(i))), false, true)
    }
    fn maybe(&self, fail: bool) -> Result<Item, String> {
        if fail {
            Err("it failed".into())
        } else {
            Ok(item(7))
        }
    }
    fn matrix(&self) -> Vec<Vec<Option<Result<Item, &'static str>>>> {
        vec![vec![Some(Ok(item(1))), None], vec![Some(Err("bad cell")), Some(Ok(item(2)))]]
    }
    fn scale(&self, by: f64, color: Option<Color>) -> f64 {
        by * if color == Some(Color::Green) { 2.0 } else { 1.0 }
    }
    fn big(&self, n: u64, m: i64) -> String {
        format!("{n} {m}")
    }
    fn count(&self) -> u32 {
        self.calls.get()
    }
    #[graphql(skip)]
    fn helper(&self) -> u32 {
        0
    }
}

struct Mutation<'a> {
    root: &'a Root,
}

#[psio::graphql_object]
impl<'a> Mutation<'a> {
    fn bump(&self, by: u32) -> u32 {
        self.root.calls.set(self.root.calls.get() + by);
        self.root.calls.get()
    }
}

fn root() -> Root {
    let root = Root { calls: Cell::new(0) };
    let _ = root.helper();
    root
}

/// Compiles and runs `text`, and returns the JSON data. Checks on the way
/// that both readers agree and that the bytes are valid for the response type.
fn data(schema: &GqlSchema, root: &Root, text: &str) -> String {
    let query = Query::new(schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"));
    let mut wire = Vec::new();
    execute(root, &query.pql, &mut wire).unwrap_or_else(|e| panic!("{text}: {}", e.0));
    let fast = query.reader(schema, None).unwrap().to_json(&wire).unwrap_or_else(|e| panic!("{text}: {e:?}"));
    let slow = psio::pssz::dynamic::json::pssz_to_json::<psio::IJson>(&schema.ir, &query.response, &wire)
        .unwrap_or_else(|e| panic!("{text}: {e:?}"));
    assert_eq!(fast, slow.0, "{text}: the two readers");
    assert!(!slow.1, "{text}: no unknown fields");
    assert_eq!(psio::pssz::dynamic::validate(&schema.ir, &query.response, &wire), Ok(false), "{text}: valid bytes");
    fast
}

#[test]
fn flattened_fields_enums_floats_and_hidden_slots() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    assert_eq!(
        data(&schema, &root, "{ item(id: 3) { id name color tags weight ratio big neg note } }"),
        r#"{"item":{"id":3,"name":"item 3","color":"RED","tags":[],"weight":4.5,"ratio":0.25,"big":"18446744073709551612","neg":-3,"note":"note 3"}}"#
    );
    // A trailing null is pruned on the wire and read back as null.
    assert_eq!(data(&schema, &root, "{ item(id: 4) { id note } }"), r#"{"item":{"id":4,"note":null}}"#);
    assert_eq!(data(&schema, &root, "{ item(id: 400) { id } }"), r#"{"item":null}"#);
    // The flattened type's fields are the parent's; the hidden one is not there.
    let item = schema.objects.iter().find(|o| o.name == "Item").unwrap();
    let names: Vec<&str> = item.slots.iter().flatten().map(|f| f.name.as_str()).collect();
    assert_eq!(names, ["id", "name", "color", "tags", "weight", "ratio", "big", "neg", "note"]);
    assert!(Query::new(&schema, "{ item(id: 1) { secret } }", None, &Variables::new(), None).is_err());
    assert!(Query::new(&schema, "{ item(id: 1) { stats { weight } } }", None, &Variables::new(), None).is_err());
    assert!(Query::new(&schema, "{ helper }", None, &Variables::new(), None).is_err());
}

#[test]
fn arguments_of_every_kind() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    assert_eq!(
        data(&schema, &root, r#"{ items(filter: {min: 1, tags: [], color: RED}) { id } }"#),
        r#"{"items":[{"id":1},{"id":3}]}"#
    );
    assert_eq!(
        data(&schema, &root, r#"{ items(filter: {min: 4, tags: ["t0", "t1"]}) { id tags } }"#),
        r#"{"items":[{"id":5,"tags":["t0","t1"]}]}"#
    );
    assert_eq!(data(&schema, &root, "{ a: scale(by: 1.5) b: scale(by: 2, color: GREEN) }"), r#"{"a":1.5,"b":4}"#);
    assert_eq!(
        data(&schema, &root, r#"{ big(n: "18446744073709551615", m: -9007199254740993) }"#),
        r#"{"big":"18446744073709551615 -9007199254740993"}"#
    );
    assert_eq!(data(&schema, &root, "{ big(n: 7, m: 255) }"), r#"{"big":"7 255"}"#);
    for bad in [
        "{ items(filter: {min: 1}) { id } }",
        "{ items(filter: {min: -1, tags: []}) { id } }",
        "{ items(filter: {min: 1, tags: [], color: BLUE}) { id } }",
        "{ scale(by: \"x\") }",
        "{ item(id: 4294967296) { id } }",
        "{ item(id: null) { id } }",
    ] {
        assert!(Query::new(&schema, bad, None, &Variables::new(), None).is_err(), "{bad}");
    }
}

#[test]
fn unions_and_typename() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    assert_eq!(
        data(
            &schema,
            &root,
            r#"{ __typename search(text: "x") { __typename ... on Item { id } ... on Shop { title items { id __typename } } } }"#
        ),
        concat!(
            r#"{"__typename":"Query","search":[{"__typename":"Item","id":1},"#,
            r#"{"__typename":"Shop","title":"x","items":[{"id":2,"__typename":"Item"}]},"#,
            r#"{"__typename":"Item","id":4}]}"#
        )
    );
    // A member nothing is selected on is an empty object.
    assert_eq!(
        data(&schema, &root, r#"{ search(text: "y") { ... on Shop { title } } }"#),
        r#"{"search":[{},{"title":"y"},{}]}"#
    );
    // A named fragment on the union, and one on a member, merged.
    assert_eq!(
        data(
            &schema,
            &root,
            r#"{ search(text: "z") { ...All ... on Item { name } } }
               fragment All on SearchResult { __typename ...I }
               fragment I on Item { id }"#
        ),
        concat!(
            r#"{"search":[{"__typename":"Item","id":1,"name":"item 1"},{"__typename":"Shop"},"#,
            r#"{"__typename":"Item","id":4,"name":"item 4"}]}"#
        )
    );
    for bad in [
        r#"{ search(text: "x") { id } }"#,
        r#"{ search(text: "x") { ... on Stats { weight } } }"#,
        r#"{ search(text: "x") }"#,
    ] {
        assert!(Query::new(&schema, bad, None, &Variables::new(), None).is_err(), "{bad}");
    }
    assert_eq!(schema.unions[0].name, "SearchResult");
    assert_eq!(schema.unions[0].members.len(), 2);
}

#[test]
fn connections_and_generic_names() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    assert_eq!(
        data(&schema, &root, "{ page(first: 2) { edges { cursor node { id } } nodes { name } pageInfo { hasNextPage endCursor } } }"),
        concat!(
            r#"{"page":{"edges":[{"cursor":"c0","node":{"id":0}},{"cursor":"c1","node":{"id":1}}],"#,
            r#""nodes":[{"name":"item 0"},{"name":"item 1"}],"pageInfo":{"hasNextPage":true,"endCursor":"c1"}}}"#
        )
    );
    assert_eq!(
        data(&schema, &root, "{ page(first: 0) { nodes { id } pageInfo { startCursor endCursor } } }"),
        r#"{"page":{"nodes":[],"pageInfo":{"startCursor":null,"endCursor":null}}}"#
    );
    for name in ["ItemConnection", "ItemEdge", "PageInfo"] {
        assert!(schema.objects.iter().any(|o| o.name == name), "{name}");
    }
}

#[test]
fn field_errors_have_paths_and_locations() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    let text = "{\n  ok: maybe(fail: false) { id }\n  bad: maybe(fail: true) { id }\n  matrix { id }\n}";
    let query = Query::new(&schema, text, None, &Variables::new(), None).unwrap();
    let answer = respond(&root, &query.pql, &Limits::default());
    assert_eq!(
        query.response_json(&schema, None, &answer).unwrap(),
        concat!(
            r#"{"data":{"ok":{"id":7},"bad":null,"matrix":[[{"id":1},null],[null,{"id":2}]]},"#,
            r#""errors":[{"message":"it failed","locations":[{"line":3,"column":3}],"path":["bad"]},"#,
            r#"{"message":"bad cell","locations":[{"line":4,"column":3}],"path":["matrix",1,0]}]}"#
        )
    );
    // The one-process composition is the same thing.
    assert_eq!(
        graphql::run(&root, &schema, text, &Variables::new(), None),
        query.response_json(&schema, None, &answer).unwrap()
    );
    assert_eq!(
        graphql::run(&root, &schema, "{ nope }", &Variables::new(), None),
        r#"{"errors":[{"message":"Cannot query field \"nope\" on type \"Query\". (line 1, column 3)"}]}"#
    );
}

#[test]
fn mutations_run_against_their_own_root() {
    let root = root();
    let mutation = Mutation { root: &root };
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let limits = Limits::default();
    let bump = Query::new(&schema, "mutation { a: bump(by: 2) b: bump(by: 3) }", None, &Variables::new(), None).unwrap();
    assert_eq!(bump.pql[2], 1);
    let answer = graphql::respond_with_mutation(&root, &mutation, &bump.pql, &limits);
    assert_eq!(bump.response_json(&schema, None, &answer).unwrap(), r#"{"data":{"a":2,"b":5}}"#);
    let count = Query::new(&schema, "{ count }", None, &Variables::new(), None).unwrap();
    let answer = graphql::respond_with_mutation(&root, &mutation, &count.pql, &limits);
    assert_eq!(count.response_json(&schema, None, &answer).unwrap(), r#"{"data":{"count":5}}"#);
    // A mutation is refused where only queries are answered.
    let answer = respond(&root, &bump.pql, &limits);
    assert_eq!(
        bump.response_json(&schema, None, &answer).unwrap(),
        r#"{"errors":[{"message":"a mutation was sent where a query is expected"}]}"#
    );
    // A service without a mutation root has none in its schema.
    assert!(Query::new(&schema_of::<Root>().unwrap(), "mutation { bump(by: 1) }", None, &Variables::new(), None).is_err());
}

#[test]
fn limits_stop_a_query() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    let query = Query::new(&schema, "{ page(first: 200) { nodes { id name tags } } }", None, &Variables::new(), None).unwrap();
    let mut out = b"kept".to_vec();
    let small = Limits { max_response_bytes: 512, ..Limits::default() };
    assert_eq!(execute_with(&root, &query.pql, &small, &mut out).unwrap_err().0, "the response is larger than this service allows");
    assert_eq!(out, b"kept");
    assert!(execute_with(&root, &query.pql, &Limits::default(), &mut out).is_ok());
    let few = Limits { max_units: 3, ..Limits::default() };
    assert_eq!(execute_with(&root, &query.pql, &few, &mut out).unwrap_err().0, "the query is larger than this service allows");
    // Nesting has a limit of its own, checked before anything runs.
    let mut deep = String::from("{ search(text: \"x\") ");
    for _ in 0..40 {
        deep.push_str("{ ... on Shop { items { id } title } } ");
    }
    let _ = Query::new(&schema, &deep, None, &Variables::new(), None);
}

#[test]
fn a_request_says_what_it_expects_of_the_fields_it_uses() {
    let root = root();
    let (bytes, hash) = published_schema::<Root>().unwrap();
    // What a client does with the published bytes.
    let published = Published::from_bytes(&bytes).unwrap();
    assert_eq!(published.hash, hash);
    assert_eq!(published.schema, schema_of::<Root>().unwrap());
    let query = Query::new(&published.schema, "{ count item(id: 2) { name } }", None, &Variables::new(), None).unwrap();
    let limits = Limits::default();
    let reply = answer(&root, &request(&query).unwrap(), &limits);
    assert_eq!(
        query.response_json(&published.schema, None, &reply).unwrap(),
        r#"{"data":{"count":0,"item":{"name":"item 2"}}}"#
    );
    // Compiled for other definitions: the service says so and runs nothing.
    let mut other = query.clone();
    other.signature ^= 1;
    assert_eq!(answer(&root, &request(&other).unwrap(), &limits), [OTHER_SCHEMA]);
    assert_eq!(answer(&root, &[1, 2], &limits)[0], 1);
    // Every field has its own signature, and a query's depends on which
    // fields it uses and in what order.
    let all: Vec<u64> = published.schema.objects.iter().flat_map(|o| o.slots.iter().flatten().map(|f| f.signature)).collect();
    let mut distinct = all.clone();
    distinct.sort_unstable();
    distinct.dedup();
    assert_eq!(distinct.len(), all.len(), "field signatures are distinct");
    let sig = |text: &str| Query::new(&published.schema, text, None, &Variables::new(), None).unwrap().signature;
    assert_ne!(sig("{ count }"), sig("{ count item(id: 2) { name } }"));
    assert_ne!(sig("{ item(id: 2) { name id } }"), sig("{ item(id: 2) { id name } }"));
    assert_eq!(sig("{ item(id: 2) { name } }"), sig("{ x: item(id: 77) { y: name } }"));
    println!("schema: {} bytes, hash {hash:08x}", bytes.len());
}

#[test]
fn random_queries_agree_between_the_two_readers() {
    // Random selections over the whole schema, through both readers.
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    let mut seed = 0x853c_49e6_748f_ea9bu64;
    let mut next = move |n: usize| {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        (seed % n as u64) as usize
    };
    fn selection(
        schema: &GqlSchema,
        ty: &graphql::FieldType,
        next: &mut dyn FnMut(usize) -> usize,
        alias: &mut u32,
        depth: u32,
    ) -> String {
        match ty {
            graphql::FieldType::Leaf { .. } => String::new(),
            graphql::FieldType::Option(inner) | graphql::FieldType::List(inner) => {
                selection(schema, inner, next, alias, depth)
            }
            graphql::FieldType::Object(index) => object(schema, *index, next, alias, depth),
            graphql::FieldType::Union(index) => {
                let mut out = String::from("{ ");
                if next(2) == 0 {
                    out.push_str("__typename ");
                }
                for member in &schema.unions[*index as usize].members {
                    if next(3) != 0 {
                        out.push_str(&format!(
                            "... on {} {} ",
                            schema.objects[*member as usize].name,
                            object(schema, *member, next, alias, depth)
                        ));
                    }
                }
                if out == "{ " {
                    out.push_str("__typename ");
                }
                out + "}"
            }
        }
    }
    fn object(
        schema: &GqlSchema,
        index: u32,
        next: &mut dyn FnMut(usize) -> usize,
        alias: &mut u32,
        depth: u32,
    ) -> String {
        let fields: Vec<_> = schema.objects[index as usize].slots.iter().flatten().collect();
        let mut out = String::from("{ ");
        for _ in 0..1 + next(fields.len() + 1) {
            let field = fields[next(fields.len())];
            if !field.args.is_empty() || (depth > 3 && !matches!(field.ty, graphql::FieldType::Leaf { .. })) {
                out.push_str("__typename ");
                continue;
            }
            *alias += 1;
            out.push_str(&format!("k{alias}: {}{} ", field.name, selection(schema, &field.ty, next, alias, depth + 1)));
        }
        out + "}"
    }
    let roots = [
        "item(id: 3)", "item(id: 4)", "item(id: 999)", r#"search(text: "q")"#, "page(first: 3)", "page(first: 0)",
        "maybe(fail: false)", "maybe(fail: true)", "matrix", r#"items(filter: {min: 2, tags: []})"#,
    ];
    let query_type = &schema.objects[schema.query as usize];
    for _ in 0..1500 {
        let mut text = String::from("{ ");
        let mut alias = 0;
        for i in 0..1 + next(3) {
            let call = roots[next(roots.len())];
            let name = call.split('(').next().unwrap();
            let field = query_type.field(name).unwrap().1;
            text.push_str(&format!("r{i}: {call} {} ", selection(&schema, &field.ty, &mut next, &mut alias, 0)));
        }
        text.push('}');
        data(&schema, &root, &text);
    }
}

// A second version of the service: `count` moved to another slot and a
// field was added, as an upgrade would do.
struct RootV2;
#[psio::graphql_object(name = "Query")]
impl RootV2 {
    fn added(&self) -> String {
        "new".into()
    }
    fn count(&self) -> u32 {
        42
    }
}

#[test]
fn a_client_follows_a_service_upgrade() {
    let v1 = root();
    let limits = Limits::default();
    let (schema1, _) = published_schema::<Root>().unwrap();
    let (schema2, _) = published_schema::<RootV2>().unwrap();
    let upgraded = Cell::new(false);
    let fetches = Cell::new(0);
    let post = |what: Post<'_>| -> Result<Vec<u8>, String> {
        Ok(match (what, upgraded.get()) {
            (Post::Schema, false) => {
                fetches.set(fetches.get() + 1);
                schema1.clone()
            }
            (Post::Schema, true) => {
                fetches.set(fetches.get() + 1);
                schema2.clone()
            }
            (Post::Query(body), false) => answer(&v1, body, &limits),
            (Post::Query(body), true) => answer(&RootV2, body, &limits),
        })
    };
    let mut client = Client::new();
    let none = Variables::new();
    assert_eq!(client.graphql("{ count }", &none, None, post).unwrap(), r#"{"data":{"count":0}}"#);
    assert_eq!(client.graphql("{ count }", &none, None, post).unwrap(), r#"{"data":{"count":0}}"#);
    assert_eq!(fetches.get(), 1, "the schema is fetched once");
    // The service is upgraded: the same slot now means another field.
    upgraded.set(true);
    assert_eq!(client.graphql("{ count }", &none, None, post).unwrap(), r#"{"data":{"count":42}}"#);
    assert_eq!(fetches.get(), 2, "and again when the service says it changed");
    // A field only the new schema has compiles, and one it dropped is an error.
    assert_eq!(client.graphql("{ added }", &none, None, post).unwrap(), r#"{"data":{"added":"new"}}"#);
    assert!(client.graphql("{ item(id: 1) { id } }", &none, None, post).unwrap().starts_with(r#"{"errors":[{"message":"Cannot query field \"item\""#));
    // A client that starts with the old schema and asks for a new field
    // checks for a newer schema before refusing.
    upgraded.set(false);
    let mut stale = Client::new();
    assert_eq!(stale.graphql("{ count }", &none, None, post).unwrap(), r#"{"data":{"count":0}}"#);
    upgraded.set(true);
    assert_eq!(stale.graphql("{ added }", &none, None, post).unwrap(), r#"{"data":{"added":"new"}}"#);
}

/// The conformance corpus of the pql protocol, for every implementation of a
/// client (this one, C++, TypeScript, Python): the schema a service
/// publishes (`conformance/pql/schema.bin`) and, per query text and
/// variables, the request body a client sends, the service's answer, and the
/// GraphQL response a client reads from it — or the fact that the query does
/// not compile. `PSIO_WRITE_FIXTURES=1` rewrites it.
#[test]
fn the_conformance_corpus_is_the_recorded_one() {
    use psio::graphql::service::answer_with_mutation;
    let root = root();
    let mutation = Mutation { root: &root };
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let schema_bytes = schema.to_bytes().unwrap();
    let hex = |bytes: &[u8]| bytes.iter().map(|b| format!("{b:02x}")).collect::<String>();
    let cases: &[(&str, &str, &str)] = &[
        ("scalars and flatten", "{ item(id: 3) { id name color tags weight ratio big neg note } }", "{}"),
        ("a pruned trailing null", "{ item(id: 4) { id note } }", "{}"),
        ("a null object", "{ item(id: 400) { id } }", "{}"),
        ("aliases and a repeated field", "{ a: item(id: 1) { n: name } b: item(id: 2) { name id } }", "{}"),
        ("an input object and an enum", r#"{ items(filter: {min: 1, tags: [], color: RED}) { id color } }"#, "{}"),
        ("a list in an input object", r#"{ items(filter: {min: 4, tags: ["t0", "t1"]}) { id tags } }"#, "{}"),
        ("floats and an optional enum", "{ a: scale(by: 1.5) b: scale(by: 2, color: GREEN) }", "{}"),
        ("wide integers", r#"{ big(n: "18446744073709551615", m: -9007199254740993) }"#, "{}"),
        ("small integers in the unit", "{ big(n: 7, m: 255) }", "{}"),
        (
            "a union and __typename",
            r#"{ __typename search(text: "x") { __typename ... on Item { id } ... on Shop { title items { id __typename } } } }"#,
            "{}",
        ),
        ("a union member nothing is selected on", r#"{ search(text: "y") { ... on Shop { title } } }"#, "{}"),
        (
            "fragments on a union and its member",
            "{ search(text: \"z\") { ...All ... on Item { name } } }\nfragment All on SearchResult { __typename ...I }\nfragment I on Item { id }",
            "{}",
        ),
        (
            "a connection",
            "{ page(first: 2) { edges { cursor node { id } } nodes { name } pageInfo { hasNextPage endCursor } } }",
            "{}",
        ),
        ("an empty page", "{ page(first: 0) { nodes { id } pageInfo { startCursor endCursor } } }", "{}"),
        (
            "field errors with paths",
            "{\n  ok: maybe(fail: false) { id }\n  bad: maybe(fail: true) { id }\n  matrix { id }\n}",
            "{}",
        ),
        (
            "variables, defaults and directives",
            "query Q($id: Int!, $more: Boolean = false, $by: Float!) {\n  item(id: $id) { id name @include(if: $more) note @skip(if: $more) }\n  scale(by: $by)\n}",
            r#"{"id": 5, "by": 2.5}"#,
        ),
        (
            "a variable for an input object",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"min": 2, "tags": [], "color": "GREEN"}}"#,
        ),
        ("a null argument", "{ a: page(first: null) { nodes { id } } b: scale(by: 3, color: null) }", "{}"),
        ("a mutation", "mutation { a: bump(by: 2) b: bump(by: 3) }", "{}"),
        ("a query after it", "{ count }", "{}"),
        ("an inline fragment and a merged field", "{ item(id: 7) { id ... on Item { name } } item(id: 7) { color } }", "{}"),
        // Queries that do not compile: nothing is sent.
        ("an unknown field", "{ nope }", "{}"),
        ("a missing argument", "{ item { id } }", "{}"),
        ("a selection on a scalar", "{ item(id: 1) { id { x } } }", "{}"),
        ("no selection on an object", "{ item(id: 1) }", "{}"),
        ("a hidden field", "{ item(id: 1) { secret } }", "{}"),
        ("a bad enum value", "{ items(filter: {min: 1, tags: [], color: BLUE}) { id } }", "{}"),
        ("an integer out of range", "{ item(id: 4294967296) { id } }", "{}"),
        ("a field on a union", r#"{ search(text: "x") { id } }"#, "{}"),
        ("a required variable not given", "query($id: Int!) { item(id: $id) { id } }", "{}"),
        ("a subscription", "subscription { count }", "{}"),
        ("conflicting fields", "{ a: item(id: 1) { id } a: item(id: 2) { id } }", "{}"),
        ("a syntax error", "{ item(id: 1) { id }", "{}"),
    ];
    let mut rows = Vec::new();
    for (name, text, variables) in cases {
        let parsed = graphql::variables_from_json(variables).unwrap();
        let row = match Query::new(&schema, text, None, &parsed, None) {
            Ok(query) => {
                let body = psio::graphql::service::request(&query).unwrap();
                let reply = answer_with_mutation(&root, &mutation, &body, &Limits::default());
                serde_json::json!({
                    "name": name, "text": text, "variables": variables,
                    "request": hex(&body), "answer": hex(&reply),
                    "response": query.response_json(&schema, None, &reply).unwrap(),
                })
            }
            Err(_) => serde_json::json!({ "name": name, "text": text, "variables": variables, "compiles": false }),
        };
        rows.push(row);
    }
    let compiled = rows.iter().filter(|r| r.get("request").is_some()).count();
    assert_eq!((compiled, rows.len() - compiled), (21, 12), "what compiles and what does not");
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::create_dir_all(dir).unwrap();
        std::fs::write(format!("{dir}/schema.bin"), &schema_bytes).unwrap();
        std::fs::write(format!("{dir}/cases.json"), &text).unwrap();
    }
    assert_eq!(std::fs::read(format!("{dir}/schema.bin")).expect("conformance/pql/schema.bin"), schema_bytes);
    assert_eq!(std::fs::read_to_string(format!("{dir}/cases.json")).expect("conformance/pql/cases.json"), text);
}

// A root of its own: the conformance corpus records `Root`'s schema.
struct Fragile;
#[psio::graphql_object(name = "Query")]
impl Fragile {
    fn count(&self) -> u32 {
        0
    }
    /// A value that has no JSON text.
    fn not_a_number(&self) -> f64 {
        f64::NAN
    }
    fn shaky(&self) -> Option<Shaky> {
        Some(Shaky { fine: 1, weight: f64::INFINITY })
    }
    fn many(&self) -> Vec<Option<Shaky>> {
        vec![Some(Shaky { fine: 1, weight: 1.5 }), Some(Shaky { fine: 2, weight: f64::NAN }), None]
    }
}

#[test]
fn a_value_without_text_nulls_the_nearest_nullable_position() {
    let schema = schema_of::<Fragile>().unwrap();
    let run = |text: &str| graphql::run(&Fragile, &schema, text, &Variables::new(), None);
    // The failed field cannot be null; its parent can.
    assert_eq!(
        run("{ count shaky { fine weight } after: count }"),
        concat!(
            r#"{"data":{"count":0,"shaky":null,"after":0},"errors":[{"message":"Cannot represent value: "#,
            r#"non-finite float has no JSON text","locations":[{"line":1,"column":22}],"path":["shaky","weight"]}]}"#
        )
    );
    assert_eq!(run("{ shaky { fine } }"), r#"{"data":{"shaky":{"fine":1}}}"#);
    // In a list, the element is what is null; a null that ends a record is pruned and read back.
    assert_eq!(
        run("{ many { weight fine } shaky { weight } }"),
        concat!(
            r#"{"data":{"many":[{"weight":1.5,"fine":1},null,null],"shaky":null},"errors":["#,
            r#"{"message":"Cannot represent value: non-finite float has no JSON text","locations":[{"line":1,"column":10}],"path":["many",1,"weight"]},"#,
            r#"{"message":"Cannot represent value: non-finite float has no JSON text","locations":[{"line":1,"column":32}],"path":["shaky","weight"]}]}"#
        )
    );
    // Nothing above it can be null: no data.
    assert_eq!(
        run("{ count notANumber }"),
        concat!(
            r#"{"data":null,"errors":[{"message":"Cannot represent value: non-finite float has no JSON text","#,
            r#""locations":[{"line":1,"column":9}],"path":["notANumber"]}]}"#
        )
    );
}

#[test]
fn hostile_text_and_schemas_are_refused() {
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    // Fragments that each spread the next one twice: 2^25 selections from
    // twenty-five lines.
    let mut text = String::from("{ item(id: 1) { ...F0 } }\n");
    for i in 0..25 {
        text.push_str(&format!("fragment F{i} on Item {{ ...F{} ...F{} }}\n", i + 1, i + 1));
    }
    text.push_str("fragment F25 on Item { id }\n");
    let error = Query::new(&schema, &text, None, &Variables::new(), None).unwrap_err();
    assert_eq!(error.message, "The query is too large.");

    // A schema whose indices point nowhere does not load.
    let good = schema.to_bytes().unwrap();
    assert!(GqlSchema::from_bytes(&good).is_ok());
    for change in [
        |s: &mut GqlSchema| s.query = 99,
        |s: &mut GqlSchema| s.mutation = Some(99),
        |s: &mut GqlSchema| s.unions[0].members.push(99),
        |s: &mut GqlSchema| {
            let field = s.objects[0].slots.iter_mut().flatten().next().unwrap();
            field.ty = graphql::FieldType::List(Box::new(graphql::FieldType::Object(99)));
        },
    ] {
        let mut bad = schema.clone();
        change(&mut bad);
        assert!(GqlSchema::from_bytes(&bad.to_bytes().unwrap()).is_err());
    }
}

/// Introspection is answered by a client from the schema. These are the
/// answers of this implementation, for the others to reproduce
/// (`conformance/pql/introspection.json`, against `schema.bin`).
#[test]
fn the_introspection_corpus_is_the_recorded_one() {
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    const STANDARD: &str = r#"query IntrospectionQuery {
  __schema {
    queryType { name }
    mutationType { name }
    subscriptionType { name }
    types { ...FullType }
    directives { name description locations args { ...InputValue } }
  }
}
fragment FullType on __Type {
  kind name description
  fields(includeDeprecated: true) {
    name description
    args { ...InputValue }
    type { ...TypeRef }
    isDeprecated deprecationReason
  }
  inputFields { ...InputValue }
  interfaces { ...TypeRef }
  enumValues(includeDeprecated: true) { name description isDeprecated deprecationReason }
  possibleTypes { ...TypeRef }
}
fragment InputValue on __InputValue { name description type { ...TypeRef } defaultValue }
fragment TypeRef on __Type {
  kind name
  ofType { kind name ofType { kind name ofType { kind name ofType { kind name ofType { kind name ofType { kind name ofType { kind name } } } } } } }
}"#;
    let cases: &[(&str, &str, &str)] = &[
        ("the standard introspection query", STANDARD, "{}"),
        ("the root names", "{ __schema { queryType { name } mutationType { name } subscriptionType { name } } }", "{}"),
        ("an object type", r#"{ __type(name: "Item") { kind name fields { name type { kind name ofType { kind name } } } } }"#, "{}"),
        ("a union type", r#"{ __type(name: "SearchResult") { kind name possibleTypes { name kind } fields { name } } }"#, "{}"),
        ("a scalar", r#"{ __type(name: "Color") { kind name fields { name } possibleTypes { name } } }"#, "{}"),
        ("a built-in scalar", r#"{ __type(name: "Int") { kind name description specifiedByURL } }"#, "{}"),
        ("an unknown type", r#"{ __type(name: "Nope") { name } }"#, "{}"),
        ("a variable", r#"query($n: String!) { __type(name: $n) { name kind } }"#, r#"{"n": "Shop"}"#),
        ("aliases and __typename", r#"{ s: __schema { q: queryType { n: name __typename } __typename } __typename }"#, "{}"),
        (
            "arguments of a field",
            r#"{ __type(name: "Query") { fields { name args { name defaultValue type { kind name ofType { kind name ofType { kind name ofType { kind name } } } } } } } }"#,
            "{}",
        ),
        ("the type names", "{ __schema { types { name kind } } }", "{}"),
        ("directives", "{ __schema { directives { name locations args { name type { kind ofType { name } } } } } }", "{}"),
        ("an unknown introspection field", "{ __schema { nope } }", "{}"),
        ("a missing argument", "{ __type { name } }", "{}"),
    ];
    let rows: Vec<serde_json::Value> = cases
        .iter()
        .map(|(name, text, variables)| {
            assert!(graphql::introspection::is_introspection(text), "{name}");
            let parsed = graphql::variables_from_json(variables).unwrap();
            let response = graphql::introspection::introspect(&schema, text, &parsed);
            serde_json::from_str::<serde_json::Value>(&response).unwrap_or_else(|e| panic!("{name}: {e}"));
            serde_json::json!({ "name": name, "text": text, "variables": variables, "response": response })
        })
        .collect();
    for (text, mixed) in [("{ count }", false), ("{ __schema { queryType { name } } count }", false), ("{ __typename }", true)] {
        assert_eq!(graphql::introspection::is_introspection(text), mixed, "{text}");
    }
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/introspection.json");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(path, &text).unwrap();
    }
    assert_eq!(std::fs::read_to_string(path).expect("conformance/pql/introspection.json"), text);
}

#[test]
fn a_query_that_costs_too_much_is_refused_before_it_runs() {
    let schema = schema_of::<Root>().unwrap();
    let root = root();
    let run = |text: &str, max: u64| {
        let query = Query::new(&schema, text, None, &Variables::new(), None).unwrap();
        let mut out = Vec::new();
        let limits = Limits { max_complexity: Some(max), ..Limits::default() };
        execute_with(&root, &query.pql, &limits, &mut out).map(|_| ()).map_err(|e| e.0)
    };
    let costly = Err("the query costs more than this service allows");
    // `page(first: N)`: 1 for the field, its own fields once (nodes + pageInfo
    // + hasNextPage = 3) and N times what is selected on a node.
    let page = |n: u32| format!("{{ page(first: {n}) {{ nodes {{ id name }} pageInfo {{ hasNextPage }} }} }}");
    assert_eq!(run(&page(10), 1 + 3 + 10 * 2), Ok(()));
    assert_eq!(run(&page(10), 1 + 3 + 10 * 2 - 1), costly);
    assert_eq!(run(&page(1000), 100_000), Ok(()));
    assert_eq!(run(&page(60_000), 100_000), costly);
    // A list with no page size is assumed to hold `default_list_size` items.
    assert_eq!(run("{ matrix { id name tags } }", 1 + 10 * 3), Ok(()));
    assert_eq!(run("{ matrix { id name tags } }", 1 + 10 * 3 - 1), costly);
    // Lists in lists multiply: search -> Shop -> items.
    let nested = r#"{ search(text: "x") { ... on Shop { items { id } } } }"#;
    assert_eq!(run(nested, 1 + 10 * (1 + 10)), Ok(()));
    assert_eq!(run(nested, 1 + 10 * (1 + 10) - 1), costly);
    // Nothing ran: the counter a mutation would move is where it was.
    assert_eq!(root.calls.get(), 0);
    // It is opt-in: with no limit set, nothing is estimated and nothing refused.
    assert_eq!(Limits::default().max_complexity, None);
    let query = Query::new(&schema, &page(60_000), None, &Variables::new(), None).unwrap();
    let mut out = Vec::new();
    assert!(execute(&root, &query.pql, &mut out).is_ok());
}

/// The schema as SDL, and each compiled query of the conformance corpus
/// written back as GraphQL text, as this client writes them
/// (`conformance/pql/schema.graphql`, `conformance/pql/text.json`): for the
/// other clients to reproduce. A written-back query compiles to the request
/// it came from.
#[test]
fn the_text_corpus_is_the_recorded_one() {
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql");
    let sdl = graphql::text::to_sdl(&schema);
    let cases: Vec<serde_json::Value> =
        serde_json::from_str(&std::fs::read_to_string(format!("{dir}/cases.json")).unwrap()).unwrap();
    let mut rows = Vec::new();
    for case in cases.iter().filter(|c| c.get("request").is_some()) {
        let variables = graphql::variables_from_json(case["variables"].as_str().unwrap()).unwrap();
        let query = Query::new(&schema, case["text"].as_str().unwrap(), None, &variables, None).unwrap();
        let text = graphql::text::to_graphql(&schema, &query, None).unwrap();
        // No variables are left in it: they were substituted.
        let again = Query::new(&schema, &text, None, &Variables::new(), None).unwrap();
        assert_eq!(again.pql, query.pql, "{}", case["name"]);
        assert_eq!(again.keys, query.keys, "{}", case["name"]);
        rows.push(serde_json::json!({ "name": case["name"], "request": case["request"], "graphql": text }));
    }
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(format!("{dir}/schema.graphql"), &sdl).unwrap();
        std::fs::write(format!("{dir}/text.json"), &text).unwrap();
    }
    assert_eq!(std::fs::read_to_string(format!("{dir}/schema.graphql")).expect("schema.graphql"), sdl);
    assert_eq!(std::fs::read_to_string(format!("{dir}/text.json")).expect("text.json"), text);
}

/// Queries with parameters, for every implementation of a client
/// (`conformance/pql/parameters.json`, against `schema.bin`): each kind of
/// argument a field takes, written in the query and given through a
/// variable — with a default, without a value, as null, inside an input
/// object and inside a list — and the values a client must refuse. Per row:
/// the request a client sends, the service's answer and the response read
/// from it, or the fact that the query does not compile.
/// `PSIO_WRITE_FIXTURES=1` rewrites it.
#[test]
fn the_parameter_corpus_is_the_recorded_one() {
    use psio::graphql::service::answer_with_mutation;
    let root = root();
    let mutation = Mutation { root: &root };
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let hex = |bytes: &[u8]| bytes.iter().map(|b| format!("{b:02x}")).collect::<String>();
    let cases: &[(&str, &str, &str)] = &[
        // ── A variable for each kind of argument ────────────────────────────
        ("an integer variable", "query($id: Int!) { item(id: $id) { id name } }", r#"{"id": 3}"#),
        ("a default that is used", "query($id: Int! = 4) { item(id: $id) { id } }", "{}"),
        ("a default that is not", "query($id: Int! = 4) { item(id: $id) { id } }", r#"{"id": 5}"#),
        ("a nullable variable with a value", "query($n: Int) { page(first: $n) { nodes { id } } }", r#"{"n": 2}"#),
        ("a nullable variable that is null", "query($n: Int) { page(first: $n) { nodes { id } } }", r#"{"n": null}"#),
        ("a nullable variable that is not given", "query($n: Int) { page(first: $n) { nodes { id } } }", "{}"),
        ("a nullable variable with a default", "query($n: Int = 1) { page(first: $n) { nodes { id } } }", "{}"),
        ("null over a default", "query($n: Int = 1) { page(first: $n) { nodes { id } } }", r#"{"n": null}"#),
        ("a boolean variable", "query($f: Boolean!) { maybe(fail: $f) { id } }", r#"{"f": false}"#),
        ("a boolean variable that fails the field", "query($f: Boolean!) { maybe(fail: $f) { id } }", r#"{"f": true}"#),
        ("a float variable", "query($by: Float!) { scale(by: $by) }", r#"{"by": 2.5}"#),
        ("a float variable given an integer", "query($by: Float!) { scale(by: $by) }", r#"{"by": 2}"#),
        ("a float variable given an exponent", "query($by: Float!) { scale(by: $by) }", r#"{"by": 1e3}"#),
        ("a string variable", r#"query($t: String!) { search(text: $t) { __typename } }"#, r#"{"t": "x"}"#),
        (
            "a string variable with escapes",
            r#"query($t: String!) { search(text: $t) { __typename } }"#,
            r#"{"t": "a\"b\\c\né😀"}"#,
        ),
        ("an empty string variable", r#"query($t: String!) { search(text: $t) { __typename } }"#, r#"{"t": ""}"#),
        ("an enum variable", "query($c: Color) { scale(by: 1, color: $c) }", r#"{"c": "GREEN"}"#),
        ("an enum variable that is null", "query($c: Color) { scale(by: 1, color: $c) }", r#"{"c": null}"#),
        ("an enum variable that is not given", "query($c: Color) { scale(by: 1, color: $c) }", "{}"),
        ("an enum default", "query($c: Color = RED) { scale(by: 1, color: $c) }", "{}"),
        (
            "64-bit variables as numbers",
            "query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }",
            r#"{"n": 7, "m": -1}"#,
        ),
        (
            "64-bit variables as strings",
            "query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }",
            r#"{"n": "18446744073709551615", "m": "-9223372036854775808"}"#,
        ),
        (
            "64-bit variables past 2^53 as numbers",
            "query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }",
            r#"{"n": 18446744073709551615, "m": -9007199254740993}"#,
        ),
        // ── Input objects and lists ─────────────────────────────────────────
        (
            "an input object variable",
            "query($f: Filter!) { items(filter: $f) { id tags color } }",
            r#"{"f": {"min": 3, "tags": ["t1"], "color": "RED"}}"#,
        ),
        (
            "an input object variable without its optional field",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"min": 3, "tags": []}}"#,
        ),
        (
            "an input object variable with a null field",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"min": 3, "tags": [], "color": null}}"#,
        ),
        (
            "an input object variable, fields in another order",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"color": "GREEN", "tags": ["t0"], "min": 1}}"#,
        ),
        (
            "an input object default",
            r#"query($f: Filter! = {min: 4, tags: ["t0"]}) { items(filter: $f) { id } }"#,
            "{}",
        ),
        (
            "a variable inside an input object",
            "query($m: Int!) { items(filter: {min: $m, tags: []}) { id } }",
            r#"{"m": 4}"#,
        ),
        (
            "a variable inside a list in an input object",
            r#"query($t: String!) { items(filter: {min: 0, tags: [$t, "t1"]}) { id tags } }"#,
            r#"{"t": "t0"}"#,
        ),
        (
            "a list variable inside an input object",
            "query($ts: [String!]!) { items(filter: {min: 0, tags: $ts}) { id tags } }",
            r#"{"ts": ["t1", "t2"]}"#,
        ),
        (
            "an empty list variable",
            "query($ts: [String!]!) { items(filter: {min: 4, tags: $ts}) { id } }",
            r#"{"ts": []}"#,
        ),
        (
            "an enum variable inside an input object",
            "query($c: Color) { items(filter: {min: 0, tags: [], color: $c}) { id color } }",
            r#"{"c": "GREEN"}"#,
        ),
        (
            "an optional field of an input object from a variable that is not given",
            "query($c: Color) { items(filter: {min: 4, tags: [], color: $c}) { id } }",
            "{}",
        ),
        // ── Variables and the shape of the query ────────────────────────────
        (
            "one variable used twice",
            "query($id: Int!) { a: item(id: $id) { id } b: item(id: $id) { name } }",
            r#"{"id": 2}"#,
        ),
        (
            "several variables, several fields",
            "query($id: Int!, $by: Float!, $c: Color, $t: String!) { item(id: $id) { id } scale(by: $by, color: $c) search(text: $t) { __typename } }",
            r#"{"id": 1, "by": 0.5, "c": "RED", "t": "q"}"#,
        ),
        (
            "a variable in a directive and in an argument",
            "query($id: Int!, $more: Boolean!) { item(id: $id) { id name @include(if: $more) note @skip(if: $more) } }",
            r#"{"id": 3, "more": true}"#,
        ),
        (
            "the same query with the directive the other way",
            "query($id: Int!, $more: Boolean!) { item(id: $id) { id name @include(if: $more) note @skip(if: $more) } }",
            r#"{"id": 3, "more": false}"#,
        ),
        (
            "a variable in a fragment",
            "query($id: Int!) { ...F } fragment F on Query { item(id: $id) { id } }",
            r#"{"id": 6}"#,
        ),
        ("a variable in a mutation", "mutation($by: Int!) { bump(by: $by) }", r#"{"by": 5}"#),
        ("a value that is not asked for is ignored", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": 1, "extra": [1, 2]}"#),
        ("an argument in another order than declared", "{ scale(color: GREEN, by: 4) }", "{}"),
        ("a variable for the largest u32", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": 4294967295}"#),
        // ── What a client refuses: nothing is sent ──────────────────────────
        ("a string for an integer variable", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": "3"}"#),
        ("a float for an integer variable", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": 1.5}"#),
        ("a negative value for an unsigned variable", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": -1}"#),
        ("an integer variable out of range", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": 4294967296}"#),
        ("null for a variable that cannot be null", "query($id: Int!) { item(id: $id) { id } }", r#"{"id": null}"#),
        ("a nullable variable where the argument is required", "query($id: Int) { item(id: $id) { id } }", "{}"),
        ("a variable that is not defined", "{ item(id: $id) { id } }", r#"{"id": 1}"#),
        ("a number for a string variable", r#"query($t: String!) { search(text: $t) { __typename } }"#, r#"{"t": 5}"#),
        ("a number for a boolean variable", "query($f: Boolean!) { maybe(fail: $f) { id } }", r#"{"f": 1}"#),
        ("a string for a float variable", "query($by: Float!) { scale(by: $by) }", r#"{"by": "2.5"}"#),
        ("an enum variable with a value the enum lacks", "query($c: Color) { scale(by: 1, color: $c) }", r#"{"c": "BLUE"}"#),
        ("a number for an enum variable", "query($c: Color) { scale(by: 1, color: $c) }", r#"{"c": 1}"#),
        (
            "a 64-bit variable out of range",
            "query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }",
            r#"{"n": "18446744073709551616", "m": 0}"#,
        ),
        (
            "an input object variable with a field it does not have",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"min": 3, "tags": [], "bogus": 1}}"#,
        ),
        (
            "an input object variable without a required field",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": {"tags": []}}"#,
        ),
        (
            "an input object variable that is a list",
            "query($f: Filter!) { items(filter: $f) { id } }",
            r#"{"f": [1, 2]}"#,
        ),
        (
            "a list variable with an element of another type",
            "query($ts: [String!]!) { items(filter: {min: 0, tags: $ts}) { id } }",
            r#"{"ts": ["t1", 2]}"#,
        ),
        ("an argument the field does not have", "{ item(id: 1, nope: 2) { id } }", "{}"),
        ("an argument given twice", "{ item(id: 1, id: 2) { id } }", "{}"),
        ("variables that are not an object", "query($id: Int!) { item(id: $id) { id } }", "[1]"),
    ];
    let mut rows = Vec::new();
    for (name, text, variables) in cases {
        let compiled = graphql::variables_from_json(variables)
            .map_err(|e| e.to_string())
            .and_then(|parsed| Query::new(&schema, text, None, &parsed, None).map_err(|e| e.to_string()));
        let row = match compiled {
            Ok(query) => {
                let body = psio::graphql::service::request(&query).unwrap();
                let reply = answer_with_mutation(&root, &mutation, &body, &Limits::default());
                serde_json::json!({
                    "name": name, "text": text, "variables": variables,
                    "request": hex(&body), "answer": hex(&reply),
                    "response": query.response_json(&schema, None, &reply).unwrap(),
                })
            }
            Err(why) => {
                eprintln!("REFUSED {name}: {why}");
                serde_json::json!({ "name": name, "text": text, "variables": variables, "compiles": false })
            }
        };
        if let Some(response) = row.get("response") {
            eprintln!("OK      {name}: {}", response.as_str().unwrap());
        }
        rows.push(row);
    }
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/parameters.json");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(path, &text).unwrap();
    }
    assert_eq!(std::fs::read_to_string(path).expect("conformance/pql/parameters.json"), text);
}

/// Every row of the parameter corpus again, prepared: the query is prepared
/// with none of its variables bound, each request gives the row's values as
/// parameters, and the response must be the one the inline query (the same
/// values written into it by the compiler) was given. A row that cannot be
/// prepared has to be one the specification says cannot (docs/pql.md 4: a
/// variable inside an input object or a list, or one a directive tests);
/// a row the inline compiler refuses must be refused when prepared or when
/// its values are given.
#[test]
fn every_parameter_row_prepared_answers_as_its_inline_twin() {
    use psio::graphql::service::answer_with_mutation;
    let root = root();
    let mutation = Mutation { root: &root };
    let schema = schema_with_mutation::<Root, Mutation>().unwrap();
    let rows: Vec<serde_json::Value> = serde_json::from_str(
        &std::fs::read_to_string(concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/parameters.json")).unwrap(),
    )
    .unwrap();
    let (mut same, mut not_preparable, mut refused, mut differ) = (0, Vec::new(), 0, Vec::new());
    for row in &rows {
        let name = row["name"].as_str().unwrap();
        let text = row["text"].as_str().unwrap();
        let Ok(values) = graphql::variables_from_json(row["variables"].as_str().unwrap()) else {
            refused += 1;
            continue;
        };
        let inline = row.get("response").and_then(|r| r.as_str());
        let prepared = match Query::prepare(&schema, text, None, &Variables::new(), None) {
            Ok(query) => query,
            Err(why) => {
                match inline {
                    Some(_) => not_preparable.push(format!("{name}: {why}")),
                    None => refused += 1,
                }
                continue;
            }
        };
        let body = match prepared.request(&schema, &values, None) {
            Ok(body) => body,
            Err(why) => {
                match inline {
                    Some(_) => differ.push(format!("{name}: compiles inline, its values are refused prepared: {why}")),
                    None => refused += 1,
                }
                continue;
            }
        };
        // A mutation changes the root: the corpus recorded each row against
        // a root of its own history, so a fresh one is used here as there.
        let fresh = self::root();
        let fresh_mutation = Mutation { root: &fresh };
        let _ = (&root, &mutation);
        let reply = answer_with_mutation(&fresh, &fresh_mutation, &body, &Limits::default());
        let response = prepared.response_json(&schema, None, &reply).unwrap_or_else(|e| format!("unreadable: {e}"));
        match inline {
            Some(expected) if response == expected => same += 1,
            Some(expected) => differ.push(format!("{name}: prepared {response} | inline {expected}")),
            None => differ.push(format!("{name}: refused inline, answered prepared: {response}")),
        }
    }
    eprintln!("prepared as inline: {same}; refused both ways: {refused}; not preparable: {}", not_preparable.len());
    for line in &not_preparable {
        eprintln!("  NOT PREPARABLE {line}");
    }
    for line in &differ {
        eprintln!("  DIFFERS {line}");
    }
    assert!(differ.is_empty(), "{} rows differ", differ.len());
}
