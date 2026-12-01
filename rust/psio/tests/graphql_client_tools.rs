//! The client-side tools of `psio::graphql` that need only a `GqlSchema`:
//! a compiled query back as GraphQL text (`to_graphql`), the schema as SDL
//! (`to_sdl`), and introspection (`is_introspection`, `introspect`).

use psio::graphql::{
    self, introspect, is_introspection, schema_of, schema_with_mutation, to_graphql, to_sdl, Connection, GqlSchema,
    Query, Variables,
};
use psio::json::TextForm;
use psio::pssz::dynamic::CustomHandlers;
use psio::{GraphqlObject, GraphqlUnion, PsszPack, PsszUnpack, ToPsszSchema};
use serde_json::Value;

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
struct Tag {
    label: String,
    weight: u32,
}

#[derive(Clone, Debug, GraphqlObject)]
struct Item {
    id: u32,
    name: String,
    owner: AccountNumber,
    note: Option<String>,
    tags: Vec<Tag>,
    #[graphql(skip)]
    secret: String,
    scores: Vec<Option<i32>>,
    grid: Option<Vec<Vec<String>>>,
}

#[derive(Clone, Debug, GraphqlObject)]
struct Shop {
    title: String,
    items: Vec<Item>,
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
        owner: acct("alice"),
        note: (id % 2 == 1).then(|| format!("note {id}")),
        tags: (0..id % 3).map(|t| Tag { label: format!("t{t}"), weight: t }).collect(),
        secret: "hidden".into(),
        scores: vec![Some(1), None],
        grid: None,
    }
}

struct Root;

#[psio::graphql_object(name = "Query")]
impl Root {
    fn item(&self, id: u32) -> Option<Item> {
        (id < 100).then(|| item(id))
    }
    #[allow(clippy::too_many_arguments)]
    fn find(
        &self,
        text: String,
        limit: u32,
        offset: Option<i32>,
        tags: Vec<String>,
        owner: Option<AccountNumber>,
        big: Option<u64>,
        exact: Option<bool>,
        ratio: Option<f64>,
    ) -> Vec<Item> {
        let _ = (&text, offset, &tags, owner, big, exact, ratio, item(0).secret);
        (0..limit.min(3)).map(item).collect()
    }
    fn search(&self, text: String) -> Vec<SearchResult> {
        vec![SearchResult::Item(item(1)), SearchResult::Shop(Shop { title: text, items: vec![item(2)] })]
    }
    fn page(&self, first: Option<u32>, after: Option<String>) -> Connection<Item> {
        let _ = after;
        Connection::new((0..first.unwrap_or(2)).map(|i| (format!("c{i}"), item(i))), false, true)
    }
    fn count(&self) -> u32 {
        7
    }
}

struct Mutation;

#[psio::graphql_object]
impl Mutation {
    fn rename(&self, id: u32, name: String) -> Item {
        Item { name, ..item(id) }
    }
    fn bump(&self, by: u32) -> u32 {
        by + 1
    }
}

fn handlers() -> CustomHandlers {
    let mut handlers = CustomHandlers::new();
    handlers.add_type::<AccountNumber>().unwrap();
    handlers
}

/// The schema as a client has it: decoded from the bytes a service publishes.
fn schema() -> GqlSchema {
    let bytes = schema_with_mutation::<Root, Mutation>().unwrap().to_bytes().unwrap();
    GqlSchema::from_bytes(&bytes).unwrap()
}

// ── to_graphql ──────────────────────────────────────────────────────────────

const QUERIES: &[&str] = &[
    // a leaf, and nothing else
    "{ count }",
    // an immediate argument, an alias, `__typename`
    "{ first: item(id: 7) { id label: name __typename } kind: __typename }",
    // the same field twice under two keys
    "{ a: item(id: 1) { id } b: item(id: 2) { name note } count }",
    // an integer too large for the unit: in the heap
    "{ item(id: 70000) { id owner } }",
    // every kind of argument: strings, an immediate, a negative integer, a
    // list, a custom scalar, a 64-bit integer, a boolean, a float
    r#"{ find(text: "a \"quoted\" \\ name\n", limit: 3, offset: -5, tags: ["x", "y z"], owner: "alice",
            big: 18446744073709551615, exact: true, ratio: 0.25) { id tags { label weight } } }"#,
    // optional arguments absent, and given as null
    r#"{ find(text: "", limit: 0, tags: []) { id } }"#,
    r#"{ find(text: "éé 😀 ☃", limit: 255, offset: null, tags: [""], owner: null, ratio: -1.5e3) { name } }"#,
    // arguments out of order: sent by parameter index
    r#"{ find(tags: ["t"], limit: 256, text: "x", exact: false, big: 5) { scores grid } }"#,
    // nested sets and lists of objects
    "{ item(id: 3) { tags { label } scores note } page { nodes { id tags { weight } } } }",
    // a connection, with arguments
    r#"{ page(first: 2, after: "c0") { edges { cursor node { id name } } pageInfo { hasNextPage endCursor } nodes { id } } }"#,
    // a union: both members, one member, `__typename` on the union itself
    r#"{ search(text: "s") { ... on Item { id name } ... on Shop { title items { id } } } }"#,
    r#"{ search(text: "s") { ... on Shop { t: title } } }"#,
    r#"{ hits: search(text: "s") { __typename ... on Item { id } } }"#,
    r#"{ search(text: "s") { kind: __typename ... on Shop { title kind2: __typename } ... on Item { tags { __typename label } } } }"#,
    // mutations
    r#"mutation { rename(id: 4, name: "new") { id name } }"#,
    r#"mutation { one: bump(by: 1) two: bump(by: 1000) __typename }"#,
];

fn compile(schema: &GqlSchema, text: &str, handlers: &CustomHandlers) -> Query {
    Query::new(schema, text, None, &Variables::new(), Some(handlers)).unwrap_or_else(|e| panic!("{text}: {e}"))
}

#[test]
fn a_compiled_query_is_written_back_as_text_that_compiles_to_the_same_bytes() {
    let schema = schema();
    let handlers = handlers();
    assert!(QUERIES.len() >= 12);
    for text in QUERIES {
        let query = compile(&schema, text, &handlers);
        let written = to_graphql(&schema, &query, Some(&handlers)).unwrap_or_else(|e| panic!("{text}: {e}"));
        let again = compile(&schema, &written, &handlers);
        assert_eq!(again.pql, query.pql, "{text}\n{written}");
        assert_eq!(again.keys, query.keys, "{text}\n{written}");
        assert_eq!(written.starts_with("mutation "), text.starts_with("mutation"), "{written}");
        // Writing it again changes nothing.
        assert_eq!(to_graphql(&schema, &again, Some(&handlers)).unwrap(), written);
    }
}

#[test]
fn the_text_names_fields_keys_members_and_values() {
    let schema = schema();
    let handlers = handlers();
    let write = |text: &str| to_graphql(&schema, &compile(&schema, text, &handlers), Some(&handlers)).unwrap();
    assert_eq!(
        write(r#"{ first: item(id: 7) { id label: name __typename } kind: __typename count }"#),
        "{\n  first: item(id: 7) {\n    id\n    label: name\n    __typename\n  }\n  kind: __typename\n  count\n}"
    );
    assert_eq!(
        write(
            r#"query Q($o: AccountNumber, $n: Int = 9) {
                 find(tags: ["x", "y"], text: "a\"b", limit: $n, owner: $o, offset: null, ratio: 0.5, big: 300) { ...F }
               }
               fragment F on Item { id @include(if: true) name @skip(if: true) }"#
        ),
        "{\n  find(text: \"a\\\"b\", limit: 9, offset: null, tags: [\"x\", \"y\"], big: 300, ratio: 0.5) {\n    id\n  }\n}"
    );
    assert_eq!(
        write(r#"{ search(text: "s") { __typename ... on Shop { title } } }"#),
        "{\n  search(text: \"s\") {\n    ... on Item {\n      __typename\n    }\n    ... on Shop {\n      __typename\n      title\n    }\n  }\n}"
    );
    assert_eq!(write("mutation { bump(by: 2) }"), "mutation {\n  bump(by: 2)\n}");
    // A custom scalar is written in its text form when its handler is given.
    assert!(write(r#"{ find(text: "", limit: 1, tags: [], owner: "bob") { id } }"#).contains(r#"owner: "bob""#));
}

#[test]
fn pql_that_is_not_a_query_is_an_error_not_a_panic() {
    let schema = schema();
    let query_only = schema_of::<Root>().unwrap();
    let handlers = handlers();
    let mut seed = 0x2545_f491_4f6c_dd1du64;
    let mut next = move || {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed
    };
    let (mut tried, mut refused) = (0usize, 0usize);
    for text in QUERIES {
        let good = compile(&schema, text, &handlers);
        let mut attempt = |bad: &Query| {
            for (schema, handlers) in [(&schema, Some(&handlers)), (&query_only, None)] {
                tried += 1;
                match to_graphql(schema, bad, handlers) {
                    // What is written is at least GraphQL: it may not compile
                    // (a value out of range), but it parses.
                    Ok(written) => assert!(graphql::parser::parse(&written).is_ok(), "{written}"),
                    Err(why) => {
                        refused += 1;
                        assert!(!why.is_empty());
                    }
                }
            }
        };
        for cut in 0..good.pql.len() {
            attempt(&Query { pql: good.pql[..cut].to_vec(), ..good.clone() });
        }
        for at in 0..good.pql.len() {
            for bit in 0..8 {
                let mut bad = good.clone();
                bad.pql[at] ^= 1 << bit;
                attempt(&bad);
            }
        }
        for _ in 0..500 {
            let mut bad = good.clone();
            for _ in 0..1 + next() % 4 {
                let at = (next() % bad.pql.len() as u64) as usize;
                bad.pql[at] = next() as u8;
            }
            attempt(&bad);
        }
        // Keys that do not fit the query, or are not names.
        for cut in 0..good.keys.len() {
            attempt(&Query { keys: good.keys[..cut].to_vec(), ..good.clone() });
        }
        let mut bad = good.clone();
        bad.keys.push("extra".into());
        assert_eq!(to_graphql(&schema, &bad, Some(&handlers)).unwrap_err(), "more keys than fields");
        let mut bad = good.clone();
        bad.keys[0] = "not a name".into();
        assert!(to_graphql(&schema, &bad, Some(&handlers)).unwrap_err().contains("not a GraphQL name"));
    }
    println!("garbled pql: {tried} buffers, {refused} refused, {} written", tried - refused);
    assert!(refused > tried / 2);

    // A mutation needs a schema that has one.
    let mutation = compile(&schema, "mutation { bump(by: 2) }", &handlers);
    assert_eq!(to_graphql(&query_only, &mutation, None).unwrap_err(), "a mutation for a schema that has none");
    // An empty query selects nothing.
    let empty = Query { pql: vec![b'p', 1, 0, 0, 0, 0, 0, 0], keys: Vec::new(), ..mutation.clone() };
    assert_eq!(to_graphql(&schema, &empty, None).unwrap_err(), "an empty selection set");
    // Sets nested deeper than any compiled query: `item { ... }` is not
    // recursive, so this is refused long before the depth limit; the limit
    // itself needs a recursive type.
    #[derive(GraphqlObject)]
    struct Node {
        next: Vec<Node>,
        id: u32,
    }
    let recursive = schema_of::<Node>().unwrap();
    let levels = 5000u16;
    let mut pql = vec![b'p', 1, 0, 0];
    pql.extend_from_slice(&(2 * levels + 1).to_le_bytes());
    pql.extend_from_slice(&[0, 0]);
    for level in 0..levels {
        pql.extend_from_slice(&0x1000u16.to_le_bytes()); // `next`, with a set
        pql.extend_from_slice(&(2 * (levels - level - 1) + 1).to_le_bytes());
    }
    pql.extend_from_slice(&1u16.to_le_bytes()); // `id`
    let deep = Query { pql, keys: vec!["next".into(); usize::from(levels) + 1], ..mutation };
    assert_eq!(to_graphql(&recursive, &deep, None).unwrap_err(), "selection sets nested too deeply");
}

// ── to_sdl ──────────────────────────────────────────────────────────────────

const SDL: &str = "\
scalar AccountNumber

scalar UInt64

type Query {
  item(id: Int!): Item
  find(text: String!, limit: Int!, offset: Int, tags: [String!]!, owner: AccountNumber, big: UInt64, exact: Boolean, ratio: Float): [Item!]!
  search(text: String!): [SearchResult!]!
  page(first: Int, after: String): ItemConnection!
  count: Int!
}

type Item {
  id: Int!
  name: String!
  owner: AccountNumber!
  note: String
  tags: [Tag!]!
  scores: [Int]!
  grid: [[String!]!]
}

type Tag {
  label: String!
  weight: Int!
}

type Shop {
  title: String!
  items: [Item!]!
}

type ItemConnection {
  edges: [ItemEdge!]!
  pageInfo: PageInfo!
  nodes: [Item!]!
}

type ItemEdge {
  node: Item!
  cursor: String!
}

type PageInfo {
  hasPreviousPage: Boolean!
  hasNextPage: Boolean!
  startCursor: String
  endCursor: String
}

type Mutation {
  rename(id: Int!, name: String!): Item!
  bump(by: Int!): Int!
}

union SearchResult = Item | Shop
";

#[test]
fn the_schema_is_written_as_sdl() {
    let schema = schema();
    let sdl = to_sdl(&schema);
    assert_eq!(sdl, SDL, "\n{sdl}");
    // The text depends on the schema alone.
    assert_eq!(to_sdl(&schema), sdl);
    assert_eq!(to_sdl(&schema_with_mutation::<Root, Mutation>().unwrap()), sdl);

    // Roots that are not named `Query` and `Mutation` are named in a
    // `schema` block; a type hidden slots leave without fields is bare.
    #[derive(GraphqlObject)]
    struct Empty {
        #[graphql(skip)]
        _hidden: u32,
    }
    #[derive(GraphqlObject)]
    struct Api {
        version: Option<u16>,
        empty: Option<Vec<Option<Empty>>>,
    }
    assert_eq!(
        to_sdl(&schema_of::<Api>().unwrap()),
        "schema {\n  query: Api\n}\n\ntype Api {\n  version: Int\n  empty: [Empty]\n}\n\ntype Empty\n"
    );
    assert!(to_sdl(&schema_with_mutation::<Root, Api>().unwrap())
        .starts_with("schema {\n  query: Query\n  mutation: Api\n}\n\nscalar AccountNumber\n"));
    assert!(to_sdl(&schema_with_mutation::<Mutation, Api>().unwrap())
        .starts_with("schema {\n  query: Mutation\n  mutation: Api\n}\n\nscalar AccountNumber\n\ntype Mutation {\n"));
    // A type named `Mutation` that is not the mutation root: without the
    // block, a reader of the SDL would take it for one.
    #[derive(GraphqlObject)]
    #[graphql(name = "Query")]
    struct Holder {
        held: Mutation,
    }
    assert!(to_sdl(&schema_of::<Holder>().unwrap())
        .starts_with("schema {\n  query: Query\n}\n\nscalar AccountNumber\n\ntype Query {\n  held: Mutation!\n}\n"));
}

// ── Introspection ───────────────────────────────────────────────────────────

/// What GraphiQL sends when it opens (graphql-js `getIntrospectionQuery`).
const INTROSPECTION_QUERY: &str = r#"
    query IntrospectionQuery {
      __schema {
        queryType { name }
        mutationType { name }
        subscriptionType { name }
        types {
          ...FullType
        }
        directives {
          name
          description
          locations
          args {
            ...InputValue
          }
        }
      }
    }

    fragment FullType on __Type {
      kind
      name
      description
      fields(includeDeprecated: true) {
        name
        description
        args {
          ...InputValue
        }
        type {
          ...TypeRef
        }
        isDeprecated
        deprecationReason
      }
      inputFields {
        ...InputValue
      }
      interfaces {
        ...TypeRef
      }
      enumValues(includeDeprecated: true) {
        name
        description
        isDeprecated
        deprecationReason
      }
      possibleTypes {
        ...TypeRef
      }
    }

    fragment InputValue on __InputValue {
      name
      description
      type { ...TypeRef }
      defaultValue
    }

    fragment TypeRef on __Type {
      kind
      name
      ofType {
        kind
        name
        ofType {
          kind
          name
          ofType {
            kind
            name
            ofType {
              kind
              name
              ofType {
                kind
                name
                ofType {
                  kind
                  name
                  ofType {
                    kind
                    name
                    ofType {
                      kind
                      name
                      ofType {
                        kind
                        name
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
"#;

fn ask(schema: &GqlSchema, text: &str) -> Value {
    ask_with(schema, text, &Variables::new())
}

fn ask_with(schema: &GqlSchema, text: &str, variables: &Variables) -> Value {
    let response = introspect(schema, text, variables);
    serde_json::from_str(&response).unwrap_or_else(|e| panic!("{e}: {response}"))
}

/// A type reference as GraphQL writes it: `[String!]!`.
fn written(ty: &Value) -> String {
    match ty["kind"].as_str().unwrap() {
        "NON_NULL" => {
            assert!(ty["name"].is_null());
            format!("{}!", written(&ty["ofType"]))
        }
        "LIST" => {
            assert!(ty["name"].is_null());
            format!("[{}]", written(&ty["ofType"]))
        }
        _ => ty["name"].as_str().unwrap().to_string(),
    }
}

fn named<'a>(list: &'a Value, name: &str) -> &'a Value {
    list.as_array()
        .unwrap_or_else(|| panic!("not a list: {list}"))
        .iter()
        .find(|entry| entry["name"] == name)
        .unwrap_or_else(|| panic!("nothing named {name}"))
}

fn names(list: &Value) -> Vec<&str> {
    list.as_array().unwrap().iter().map(|entry| entry["name"].as_str().unwrap()).collect()
}

#[test]
fn the_graphiql_introspection_query_is_answered_from_the_schema() {
    let schema = schema();
    assert!(is_introspection(INTROSPECTION_QUERY));
    let response = ask(&schema, INTROSPECTION_QUERY);
    assert!(response.get("errors").is_none(), "{response}");
    let described = &response["data"]["__schema"];
    assert_eq!(described["queryType"], serde_json::json!({ "name": "Query" }));
    assert_eq!(described["mutationType"], serde_json::json!({ "name": "Mutation" }));
    assert!(described["subscriptionType"].is_null());

    // Objects and unions in schema order, then GraphQL's scalars, then the service's.
    let types = &described["types"];
    assert_eq!(
        names(types),
        [
            "Query", "Item", "Tag", "Shop", "ItemConnection", "ItemEdge", "PageInfo", "Mutation", "SearchResult",
            "Int", "Float", "String", "Boolean", "ID", "AccountNumber", "UInt64",
        ]
    );
    for ty in types.as_array().unwrap() {
        let kind = ty["kind"].as_str().unwrap();
        assert!(ty["description"].is_null() && ty["enumValues"].is_null() && ty["inputFields"].is_null());
        // `fields` and `interfaces` are lists for an object, null otherwise;
        // `possibleTypes` is a list for a union.
        assert_eq!(ty["fields"].is_array(), kind == "OBJECT", "{ty}");
        assert_eq!(ty["interfaces"], if kind == "OBJECT" { serde_json::json!([]) } else { Value::Null });
        assert_eq!(ty["possibleTypes"].is_array(), kind == "UNION", "{ty}");
    }
    for scalar in ["Int", "Float", "String", "Boolean", "ID", "AccountNumber", "UInt64"] {
        assert_eq!(named(types, scalar)["kind"], "SCALAR");
    }

    // The query root: its fields in slot order, with their arguments.
    let query = named(types, "Query");
    assert_eq!(query["kind"], "OBJECT");
    assert_eq!(names(&query["fields"]), ["item", "find", "search", "page", "count"]);
    let find = named(&query["fields"], "find");
    assert_eq!(names(&find["args"]), ["text", "limit", "offset", "tags", "owner", "big", "exact", "ratio"]);
    // A required `String` argument: NON_NULL of the scalar String.
    assert_eq!(
        named(&find["args"], "text")["type"],
        serde_json::json!({ "kind": "NON_NULL", "name": null, "ofType": { "kind": "SCALAR", "name": "String", "ofType": null } })
    );
    // An optional one: the scalar itself.
    assert_eq!(
        named(&find["args"], "offset")["type"],
        serde_json::json!({ "kind": "SCALAR", "name": "Int", "ofType": null })
    );
    let arg_types: Vec<String> = find["args"].as_array().unwrap().iter().map(|a| written(&a["type"])).collect();
    assert_eq!(arg_types, ["String!", "Int!", "Int", "[String!]!", "AccountNumber", "UInt64", "Boolean", "Float"]);
    for arg in find["args"].as_array().unwrap() {
        assert!(arg["defaultValue"].is_null() && arg["description"].is_null());
    }
    assert_eq!(written(&find["type"]), "[Item!]!");
    assert_eq!(find["isDeprecated"], false);
    assert!(find["deprecationReason"].is_null());
    assert_eq!(written(&named(&query["fields"], "item")["type"]), "Item");
    assert_eq!(written(&named(&query["fields"], "search")["type"]), "[SearchResult!]!");
    assert_eq!(written(&named(&query["fields"], "page")["type"]), "ItemConnection!");
    assert_eq!(named(&query["fields"], "count")["args"], serde_json::json!([]));

    // An object: the hidden field is not there; nullability is per level.
    let item = named(types, "Item");
    let fields: Vec<(&str, String)> = item["fields"]
        .as_array()
        .unwrap()
        .iter()
        .map(|field| (field["name"].as_str().unwrap(), written(&field["type"])))
        .collect();
    assert_eq!(
        fields,
        [
            ("id", "Int!".to_string()),
            ("name", "String!".into()),
            ("owner", "AccountNumber!".into()),
            ("note", "String".into()),
            ("tags", "[Tag!]!".into()),
            ("scores", "[Int]!".into()),
            ("grid", "[[String!]!]".into()),
        ]
    );
    assert_eq!(
        named(&item["fields"], "tags")["type"]["ofType"]["ofType"]["ofType"],
        serde_json::json!({ "kind": "OBJECT", "name": "Tag", "ofType": null })
    );
    assert_eq!(names(&named(types, "ItemConnection")["fields"]), ["edges", "pageInfo", "nodes"]);

    // A union: its members.
    let search = named(types, "SearchResult");
    assert_eq!(search["kind"], "UNION");
    assert_eq!(
        search["possibleTypes"],
        serde_json::json!([
            { "kind": "OBJECT", "name": "Item", "ofType": null },
            { "kind": "OBJECT", "name": "Shop", "ofType": null },
        ])
    );

    // The directives the compiler knows.
    assert_eq!(names(&described["directives"]), ["skip", "include"]);
    for directive in described["directives"].as_array().unwrap() {
        assert_eq!(directive["locations"], serde_json::json!(["FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"]));
        assert!(directive["description"].is_string());
        assert_eq!(names(&directive["args"]), ["if"]);
        assert_eq!(written(&directive["args"][0]["type"]), "Boolean!");
    }

    // A service without mutations.
    let query_only = schema_of::<Root>().unwrap();
    let response = ask(&query_only, INTROSPECTION_QUERY);
    assert!(response["data"]["__schema"]["mutationType"].is_null());
    assert!(!names(&response["data"]["__schema"]["types"]).contains(&"Mutation"));
}

#[test]
fn a_type_is_found_by_name() {
    let schema = schema();
    let about = |name: &str| {
        let text = format!(
            r#"{{ __type(name: "{name}") {{
                 __typename kind name description specifiedByURL
                 fields {{ name type {{ kind name ofType {{ kind name }} }} }}
                 interfaces {{ name }} possibleTypes {{ name kind }} enumValues {{ name }} inputFields {{ name }}
                 ofType {{ name }}
               }} }}"#
        );
        ask(&schema, &text)["data"]["__type"].clone()
    };
    // An object.
    let tag = about("Tag");
    assert_eq!(
        tag,
        serde_json::json!({
            "__typename": "__Type", "kind": "OBJECT", "name": "Tag", "description": null, "specifiedByURL": null,
            "fields": [
                { "name": "label",
                  "type": { "kind": "NON_NULL", "name": null, "ofType": { "kind": "SCALAR", "name": "String" } } },
                { "name": "weight",
                  "type": { "kind": "NON_NULL", "name": null, "ofType": { "kind": "SCALAR", "name": "Int" } } },
            ],
            "interfaces": [], "possibleTypes": null, "enumValues": null, "inputFields": null, "ofType": null,
        })
    );
    // A union.
    let search = about("SearchResult");
    assert_eq!(search["kind"], "UNION");
    assert!(search["fields"].is_null() && search["interfaces"].is_null());
    assert_eq!(
        search["possibleTypes"],
        serde_json::json!([{ "name": "Item", "kind": "OBJECT" }, { "name": "Shop", "kind": "OBJECT" }])
    );
    // Scalars: the service's, GraphQL's own, and one the service does not use.
    for scalar in ["AccountNumber", "UInt64", "String", "ID"] {
        let ty = about(scalar);
        assert_eq!((&ty["kind"], &ty["name"]), (&Value::from("SCALAR"), &Value::from(scalar)));
        assert!(ty["fields"].is_null() && ty["possibleTypes"].is_null() && ty["interfaces"].is_null());
    }
    // No such type.
    assert!(about("Nope").is_null());
    assert!(about("item").is_null());

    // The name from a variable; aliases; a type reference followed back into a type.
    let text = r#"query($n: String!) {
        it: __type(name: $n) { name fields { name type { ofType { name fields { name } } } } }
        other: __type(name: "Shop") { name }
        __typename
    }"#;
    assert!(is_introspection(text));
    let variables = graphql::variables_from_json(r#"{"n":"ItemEdge"}"#).unwrap();
    assert_eq!(
        ask_with(&schema, text, &variables)["data"],
        serde_json::json!({
            "it": { "name": "ItemEdge", "fields": [
                { "name": "node", "type": { "ofType": { "name": "Item", "fields": [
                    { "name": "id" }, { "name": "name" }, { "name": "owner" }, { "name": "note" },
                    { "name": "tags" }, { "name": "scores" }, { "name": "grid" },
                ] } } },
                { "name": "cursor", "type": { "ofType": { "name": "String", "fields": null } } },
            ] },
            "other": { "name": "Shop" },
            "__typename": "Query",
        })
    );
    // The variable is required.
    let response = ask(&schema, text);
    assert!(response["errors"][0]["message"].as_str().unwrap().contains("Variable \"$n\" is required."), "{response}");
}

#[test]
fn the_root_of_an_introspection_query_is_the_services_query_type() {
    // A service whose query type is not named `Query`.
    let schema = schema_of::<Mutation>().unwrap();
    let text = r#"
        query { ...Root ... on Mutation { __typename } ... { name: __typename } }
        fragment Root on Mutation { __schema { queryType { name __typename } mutationType { name } } }"#;
    assert!(is_introspection(text));
    assert_eq!(
        ask(&schema, text)["data"],
        serde_json::json!({
            "__schema": { "queryType": { "name": "Mutation", "__typename": "__Type" }, "mutationType": null },
            "__typename": "Mutation",
            "name": "Mutation",
        })
    );
    // `@skip` / `@include` and merged fields work as in any query.
    let text = r#"query($all: Boolean!) {
        __schema { queryType { name } types @include(if: $all) { name } }
        __schema { queryType { kind } directives @skip(if: true) { name } }
    }"#;
    let variables = graphql::variables_from_json(r#"{"all":false}"#).unwrap();
    assert_eq!(
        ask_with(&schema, text, &variables)["data"],
        serde_json::json!({ "__schema": { "queryType": { "name": "Mutation", "kind": "OBJECT" } } })
    );
}

#[test]
fn introspection_queries_are_told_from_the_services() {
    for text in [
        "{ __schema { types { name } } }",
        "query Q { __type(name: \"Item\") { name } }",
        "{ __typename }",
        "{ a: __schema { queryType { name } } b: __type(name: \"X\") { kind } __typename }",
        "{ ... { __schema { queryType { name } } } }",
        "{ ...F } fragment F on Query { ...G } fragment G on Query { __type(name: \"X\") { kind } }",
    ] {
        assert!(is_introspection(text), "{text}");
    }
    for text in [
        "",
        "{ __schema { types { name } }",
        "{ count }",
        "{ item(id: 1) { __typename } }",
        "{ __schema { types { name } } count }",
        "{ schema_ { types { name } } }",
        "{ ...F } fragment F on Query { __schema { queryType { name } } count }",
        "{ ...Missing }",
        "{ ...F } fragment F on Query { ...F }",
        "mutation { __typename }",
        "subscription { __schema { queryType { name } } }",
        "query A { __typename } query B { __typename }",
    ] {
        assert!(!is_introspection(text), "{text}");
    }
    // A chain of fragments longer than any tool writes is not followed.
    let mut chain = String::from("{ ...F0 }");
    for i in 0..5000 {
        chain.push_str(&format!(" fragment F{i} on Query {{ ...F{} }}", i + 1));
    }
    chain.push_str(" fragment F5000 on Query { __typename }");
    assert!(!is_introspection(&chain));
}

#[test]
fn what_cannot_be_answered_is_a_graphql_error() {
    let schema = schema();
    let message = |text: &str| {
        let response = ask(&schema, text);
        assert!(response.get("data").is_none(), "{response}");
        response["errors"][0]["message"].as_str().unwrap().to_string()
    };
    for (text, expected) in [
        ("{ __schema { nope } }", "Cannot query field \"nope\" on type \"__Schema\"."),
        ("{ __schema }", "needs a selection of subfields"),
        ("{ __type { name } }", "Argument \"name\" of field"),
        ("{ __type(name: 7) { name } }", "has an invalid value"),
        ("{ __schema { types { fields(includeDeprecated: 1) { name } } } }", "has an invalid value"),
        ("{ __schema { types { name ", "line 1"),
        ("{ count }", "Not an introspection query"),
        ("{ schema_ { types { name } } }", "Not an introspection query"),
        ("{ __schema { queryType { name } } count }", "Not an introspection query"),
        ("mutation { __typename }", "Not an introspection query"),
        ("{ ...F } fragment F on Item { __typename }", "cannot be spread on \"Query\""),
    ] {
        let message = message(text);
        assert!(message.contains(expected), "{text}: {message}");
    }
    // Deeper than a query may nest (32 selection sets): refused, not followed.
    let mut deep = String::from("{ __type(name: \"Item\") { ");
    for _ in 0..20 {
        deep.push_str("fields { type { ");
    }
    deep.push_str("name");
    for _ in 0..20 {
        deep.push_str(" } }");
    }
    deep.push_str(" } }");
    let message = message(&deep);
    assert!(message.contains("nested too deeply"), "{message}");
}
