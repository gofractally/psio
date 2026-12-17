//! Descriptions: the doc comments of a service's types, in its SDL and in
//! introspection, and nowhere else. The schema a query is compiled against
//! (the bytes a service publishes) and a query's signature are the same
//! with and without them.

use psio::graphql::parser::{parse_schema, TypeKind};
use psio::graphql::service::{answer, published_schema};
use psio::graphql::{self, introspect, schema_of, to_sdl, GqlSchema, Limits, Query, Variables};
use psio::{GraphqlObject, GraphqlUnion, PsszPack, PsszUnpack, ToPsszSchema};
use serde_json::{json, Value};

// ── The same service twice: said about, and not ─────────────────────────────

/// The service with everything said about it.
mod documented {
    use super::*;

    #[derive(Clone, Copy, Debug, PartialEq, PsszPack, PsszUnpack, ToPsszSchema)]
    #[psio(transparent)]
    pub struct Amount {
        pub value: u64,
    }
    psio::graphql_scalar!(Amount, doc = "An amount, in the token's smallest unit.", specified_by = "https://example.org/amount");

    /// An account.
    #[derive(Clone, Debug, GraphqlObject)]
    pub struct Account {
        /// The account's number.
        pub id: u32,
        /// What it is called.
        ///
        /// Shown as written: **not** unique, may hold "quotes" and a \ backslash.
        pub name: String,
        pub balance: Amount,
        /// The name before it was a handle.
        #[graphql(deprecated = "use `name`")]
        pub legacy_name: String,
        #[graphql(deprecated)]
        pub old: bool,
        #[graphql(desc = "Said by the attribute.")]
        /// (This comment is not the description: the attribute is.)
        pub flag: bool,
    }

    #[derive(Clone, Debug, GraphqlObject)]
    pub struct Token {
        pub id: u32,
    }

    /// What a search finds.
    #[derive(Clone, Debug, GraphqlUnion)]
    pub enum Found {
        Account(Account),
        Token(Token),
    }

    pub struct Query;

    /// The queries of the service.
    ///
    /// Read-only.
    #[psio::graphql_object]
    impl Query {
        /// The account with the number `id`, if there is one.
        ///
        /// - `id`: the account's number.
        fn account(&self, id: u32) -> Option<Account> {
            (id < 10).then(|| super::documented::account(id))
        }
        /// Accounts by name.
        ///
        /// # Arguments
        ///
        /// - `prefix`: what the name starts with;
        ///   matched as written, `"case"` and all.
        /// * `first_few`: how many, 10 at most.
        ///
        /// Sorted by name.
        fn accounts(&self, prefix: String, first_few: Option<u32>) -> Vec<Account> {
            let _ = prefix;
            (0..first_few.unwrap_or(2).min(10)).map(super::documented::account).collect()
        }
        /// - `text`: the bullet says this,
        fn search(&self, #[graphql(desc = "but the attribute is what is kept.")] text: String, limit: Option<u32>) -> Vec<Found> {
            let _ = (text, limit);
            vec![Found::Account(super::documented::account(1)), Found::Token(Token { id: 2 })]
        }
        /// A list that is not of the arguments stays:
        ///
        /// - `nothing`: no parameter has this name;
        /// - plain bullets stay too.
        ///
        /// ```text
        /// - `n`: inside a code block nothing is taken
        /// ```
        ///
        /// - `firstName`: by the argument's GraphQL name.
        fn notes(&self, n: u32, first_name: String) -> String {
            format!("{n} {first_name}")
        }
        /**
         * A block comment
         * is a description too.
         */
        fn block(&self) -> bool {
            true
        }
        #[doc = "Said with the attribute `doc`."]
        fn attribute(&self) -> bool {
            true
        }
        fn plain(&self, a: u32) -> u32 {
            a
        }
    }

    pub fn account(id: u32) -> Account {
        Account {
            id,
            name: format!("account {id}"),
            balance: Amount { value: u64::from(id) * 100 },
            legacy_name: String::new(),
            old: false,
            flag: true,
        }
    }
}

/// The same service with nothing said: no doc comment, no `desc`, no
/// `deprecated`, no `doc` or `specified_by` on the scalar. Everything else
/// is as in `documented`, token for token.
mod plain {
    use super::*;

    #[derive(Clone, Copy, Debug, PartialEq, PsszPack, PsszUnpack, ToPsszSchema)]
    #[psio(transparent)]
    pub struct Amount {
        pub value: u64,
    }
    psio::graphql_scalar!(Amount);

    #[derive(Clone, Debug, GraphqlObject)]
    pub struct Account {
        pub id: u32,
        pub name: String,
        pub balance: Amount,
        pub legacy_name: String,
        pub old: bool,
        pub flag: bool,
    }

    #[derive(Clone, Debug, GraphqlObject)]
    pub struct Token {
        pub id: u32,
    }

    #[derive(Clone, Debug, GraphqlUnion)]
    pub enum Found {
        Account(Account),
        Token(Token),
    }

    pub struct Query;

    #[psio::graphql_object]
    impl Query {
        fn account(&self, id: u32) -> Option<Account> {
            (id < 10).then(|| super::plain::account(id))
        }
        fn accounts(&self, prefix: String, first_few: Option<u32>) -> Vec<Account> {
            let _ = prefix;
            (0..first_few.unwrap_or(2).min(10)).map(super::plain::account).collect()
        }
        fn search(&self, text: String, limit: Option<u32>) -> Vec<Found> {
            let _ = (text, limit);
            vec![Found::Account(super::plain::account(1)), Found::Token(Token { id: 2 })]
        }
        fn notes(&self, n: u32, first_name: String) -> String {
            format!("{n} {first_name}")
        }
        fn block(&self) -> bool {
            true
        }
        fn attribute(&self) -> bool {
            true
        }
        fn plain(&self, a: u32) -> u32 {
            a
        }
    }

    pub fn account(id: u32) -> Account {
        Account {
            id,
            name: format!("account {id}"),
            balance: Amount { value: u64::from(id) * 100 },
            legacy_name: String::new(),
            old: false,
            flag: true,
        }
    }
}

/// The SDL of `documented`.
const DOCUMENTED_SDL: &str = r#""An amount, in the token's smallest unit."
scalar Amount @specifiedBy(url: "https://example.org/amount")

"""
The queries of the service.

Read-only.
"""
type Query {
  "The account with the number `id`, if there is one."
  account(
    "the account's number."
    id: Int!
  ): Account
  """
  Accounts by name.

  Sorted by name.
  """
  accounts(
    """
    what the name starts with;
    matched as written, `"case"` and all.
    """
    prefix: String!
    "how many, 10 at most."
    firstFew: Int
  ): [Account!]!
  search(
    "but the attribute is what is kept."
    text: String!
    limit: Int
  ): [Found!]!
  """
  A list that is not of the arguments stays:

  - `nothing`: no parameter has this name;
  - plain bullets stay too.

  ```text
  - `n`: inside a code block nothing is taken
  ```
  """
  notes(
    n: Int!
    "by the argument's GraphQL name."
    firstName: String!
  ): String!
  """
  A block comment
  is a description too.
  """
  block: Boolean!
  "Said with the attribute `doc`."
  attribute: Boolean!
  plain(a: Int!): Int!
}

"An account."
type Account {
  "The account's number."
  id: Int!
  """
  What it is called.

  Shown as written: **not** unique, may hold "quotes" and a \ backslash.
  """
  name: String!
  balance: Amount!
  "The name before it was a handle."
  legacyName: String! @deprecated(reason: "use `name`")
  old: Boolean! @deprecated(reason: "No longer supported")
  "Said by the attribute."
  flag: Boolean!
}

type Token {
  id: Int!
}

"What a search finds."
union Found = Account | Token
"#;

/// The SDL of `plain`: what `to_sdl` wrote before there were descriptions.
const PLAIN_SDL: &str = r#"scalar Amount

type Query {
  account(id: Int!): Account
  accounts(prefix: String!, firstFew: Int): [Account!]!
  search(text: String!, limit: Int): [Found!]!
  notes(n: Int!, firstName: String!): String!
  block: Boolean!
  attribute: Boolean!
  plain(a: Int!): Int!
}

type Account {
  id: Int!
  name: String!
  balance: Amount!
  legacyName: String!
  old: Boolean!
  flag: Boolean!
}

type Token {
  id: Int!
}

union Found = Account | Token
"#;

const QUERIES: [&str; 3] = [
    "{ account(id: 3) { id name balance legacyName old flag } }",
    "query($prefix: String!, $n: Int = 3) { accounts(prefix: $prefix, firstFew: $n) { id name } plain(a: 300) }",
    r#"{ search(text: "a", limit: 2) { __typename ... on Account { id balance } ... on Token { id } } notes(n: 1, firstName: "x") block attribute }"#,
];

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

// ── The hard rule ───────────────────────────────────────────────────────────

/// The fault this catches: anything said about a schema reaching what a
/// query is compiled against or checked with — a description packed into
/// the schema's bytes (a member of `Field`, `Arg`, `ObjectType`, `UnionType`
/// or `GqlSchema` that is not skipped), or folded into a field's signature
/// (the macro hashing the doc comment, or the bullets, with the field's
/// text).
#[test]
fn descriptions_are_not_in_the_published_schema_or_in_a_signature() {
    let documented = schema_of::<documented::Query>().unwrap();
    let plain = schema_of::<plain::Query>().unwrap();
    // The two differ in what is said, and only in that.
    assert!(documented.is_described());
    assert!(!plain.is_described());
    assert_ne!(documented, plain);
    assert_eq!(documented.clone().undescribed(), plain);

    // The published bytes: identical, and so is their hash.
    let bytes = documented.to_bytes().unwrap();
    assert_eq!(hex(&bytes), hex(&plain.to_bytes().unwrap()));
    assert_eq!(published_schema::<documented::Query>().unwrap(), published_schema::<plain::Query>().unwrap());
    // What a client loads from them says nothing.
    let loaded = GqlSchema::from_bytes(&bytes).unwrap();
    assert!(!loaded.is_described());
    assert_eq!(loaded, plain);
    assert_eq!(to_sdl(&loaded), PLAIN_SDL);

    // Every field's signature, slot by slot.
    for (described, bare) in documented.objects.iter().zip(&plain.objects) {
        assert_eq!(described.slots.len(), bare.slots.len(), "{}", described.name);
        for (a, b) in described.slots.iter().zip(&bare.slots) {
            let (a, b) = (a.as_ref().unwrap(), b.as_ref().unwrap());
            assert_eq!(a.signature, b.signature, "{}.{}", described.name, a.name);
        }
    }

    // A query compiled or prepared against either is the same bytes with
    // the same signature, and the service that is described runs the one
    // made for the service that is not (answer `0`, not `2`).
    for text in QUERIES {
        let prepare = |schema: &GqlSchema| Query::prepare(schema, text, None, &Variables::new(), None).unwrap();
        let (with, without, from_bytes) = (prepare(&documented), prepare(&plain), prepare(&loaded));
        assert_eq!(hex(&with.pql), hex(&without.pql), "{text}");
        assert_eq!(with.signature, without.signature, "{text}");
        assert_eq!(with.keys, without.keys, "{text}");
        assert_eq!((hex(&from_bytes.pql), from_bytes.signature), (hex(&with.pql), with.signature), "{text}");
        let variables = graphql::variables_from_json(r#"{"prefix":"a"}"#).unwrap();
        let body = without.request(&plain, &variables, None).unwrap();
        assert_eq!(hex(&body), hex(&with.request(&documented, &variables, None).unwrap()), "{text}");
        let answered = answer(&documented::Query, &body, &Limits::default());
        assert_eq!(answered[0], 0, "{text}: {:?}", String::from_utf8_lossy(&answered));
        assert_eq!(hex(&answered), hex(&answer(&plain::Query, &body, &Limits::default())), "{text}");
    }
}

// ── The SDL ─────────────────────────────────────────────────────────────────

/// The faults this catches: a doc comment that does not reach its type,
/// field, method, union or scalar; lines joined wrongly or their leading
/// space kept; an argument's bullet not taken out of the method's
/// description, or taken where it should stay (a code block, a name that is
/// no parameter's); the attribute not winning over the bullet; a
/// description written in the wrong GraphQL form or at the wrong place.
#[test]
fn the_sdl_has_the_descriptions_of_the_doc_comments() {
    let sdl = to_sdl(&schema_of::<documented::Query>().unwrap());
    assert_eq!(sdl, DOCUMENTED_SDL, "\n{sdl}");
}

/// A type with nothing said writes what it always did. The fault: `to_sdl`
/// writing an empty description, or laying arguments out differently, for a
/// schema without descriptions.
#[test]
fn a_schema_without_descriptions_writes_the_sdl_it_did() {
    let sdl = to_sdl(&schema_of::<plain::Query>().unwrap());
    assert_eq!(sdl, PLAIN_SDL, "\n{sdl}");
    assert!(!sdl.contains('"'));
    parse_schema(&sdl).unwrap();
}

/// The SDL with descriptions is SDL to the repo's own parser, which reads
/// back what was said; a schema loaded from bytes and given the text is the
/// service's own schema again. The faults: a description or a directive the
/// writer puts where the grammar does not have one; an escape the lexer
/// reads as something else; `describe` matching a description to the wrong
/// field or argument.
#[test]
fn the_sdl_parses_and_gives_a_loaded_schema_its_descriptions() {
    let schema = schema_of::<documented::Query>().unwrap();
    let sdl = to_sdl(&schema);
    let document = parse_schema(&sdl).unwrap();
    let kinds: Vec<(TypeKind, &str)> = document.definitions.iter().map(|d| (d.kind, d.name.as_str())).collect();
    assert_eq!(
        kinds,
        [
            (TypeKind::Scalar, "Amount"),
            (TypeKind::Object, "Query"),
            (TypeKind::Object, "Account"),
            (TypeKind::Object, "Token"),
            (TypeKind::Union, "Found"),
        ]
    );
    let query = &document.definitions[1];
    assert_eq!(query.description.as_deref(), Some("The queries of the service.\n\nRead-only."));
    let accounts = query.fields.iter().find(|f| f.name == "accounts").unwrap();
    assert_eq!(accounts.description.as_deref(), Some("Accounts by name.\n\nSorted by name."));
    assert_eq!(
        accounts.arguments[0].description.as_deref(),
        Some("what the name starts with;\nmatched as written, `\"case\"` and all.")
    );
    assert_eq!(document.definitions[4].members, ["Account", "Token"]);

    let mut loaded = GqlSchema::from_bytes(&schema.to_bytes().unwrap()).unwrap();
    assert_ne!(loaded, schema);
    loaded.describe(&sdl).unwrap();
    assert_eq!(loaded, schema);
    assert_eq!(to_sdl(&loaded), sdl);
    // Describing again, or with a text that says nothing, replaces what was said.
    loaded.describe(&sdl).unwrap();
    assert_eq!(loaded, schema);
    loaded.describe(PLAIN_SDL).unwrap();
    assert!(!loaded.is_described());
    // What is not SDL is an error, and leaves nothing half said.
    assert!(loaded.describe("{ account }").is_err());
    assert!(loaded.describe("type Query { account(: Int): Account }").is_err());
    assert!(loaded.describe("extend type Query { more: Int }").is_err());
}

/// A description goes through the text and comes back exactly, whatever it
/// holds. The faults: a `"""` or a backslash written unescaped; a text that
/// a block string would change (blank lines at its ends, lines that are all
/// indented, a carriage return, a control character) written as one anyway.
#[test]
fn a_description_survives_the_text_whatever_it_holds() {
    let texts: [(&str, &str); 22] = [
        ("one plain line", "\""),
        ("", "\""),
        ("with \"quotes\"", "\"\"\""),
        ("with a \\ backslash", "\"\"\""),
        ("two\nlines", "\"\"\""),
        ("a blank line\n\nand **Markdown** with `code`, a [link](https://example.org) and\n\n    an indented block", "\"\"\""),
        ("three \"\"\" quotes", "\"\"\""),
        ("an escaped \\\"\"\" block quote", "\"\"\""),
        ("four \"\"\"\" and six \"\"\"\"\"\" quotes", "\"\"\""),
        ("ends with a quote\"", "\"\"\""),
        ("\"starts with a quote", "\"\"\""),
        ("ends with a backslash\\", "\"\"\""),
        ("\\u0041 is not an escape, nor is \\n", "\"\"\""),
        ("  starts with spaces", "\""),
        ("  every line\n  is indented \"alike\"", "\""),
        ("\nstarts with a blank line \\", "\""),
        ("ends with a blank line \\\n", "\""),
        ("a line of spaces\n   \nbetween \"two\"", "\""),
        ("a carriage\r\nreturn", "\""),
        ("a tab\tinside \"a\" line\n\tand at the start of one", "\"\"\""),
        ("a control \u{1} character and a delete \u{7f}", "\""),
        ("Unicode: é, 日本語, 🙂, and a line separator \u{2028} \"kept\"", "\"\"\""),
    ];
    let bare = schema_of::<plain::Query>().unwrap();
    for (text, form) in texts {
        // Said of a type, a field, an argument, a union and a scalar at once.
        let mut schema = bare.clone();
        schema.objects[0].description = Some(text.into());
        let field = schema.objects[0].slots[1].as_mut().unwrap();
        field.description = Some(text.into());
        field.deprecation = Some(text.into());
        field.args[1].description = Some(text.into());
        schema.unions[0].description = Some(text.into());
        schema.scalars.push(graphql::ScalarDoc {
            name: "Amount".into(),
            description: Some(text.into()),
            specified_by: Some(text.into()),
        });
        let sdl = to_sdl(&schema);
        // The form: a string for one plain line, a block string otherwise,
        // a string with escapes where a block string cannot hold the text.
        let written = sdl.lines().next().unwrap();
        assert!(written.starts_with('"'), "{text:?} is written {written:?}");
        assert_eq!(written == "\"\"\"", form == "\"\"\"", "{text:?} is written {written:?}");
        let mut read = bare.clone();
        read.describe(&sdl).unwrap_or_else(|e| panic!("{text:?}: {} at {:?}\n{sdl}", e.message, e.pos));
        assert_eq!(read.objects[0].description.as_deref(), Some(text), "\n{sdl}");
        assert_eq!(read, schema, "{text:?}\n{sdl}");
        assert_eq!(to_sdl(&read), sdl);
    }
}

// ── Introspection ───────────────────────────────────────────────────────────

fn ask(schema: &GqlSchema, text: &str) -> Value {
    let response: Value = serde_json::from_str(&introspect(schema, text, &Variables::new())).unwrap();
    assert!(response.get("errors").is_none(), "{response}");
    response["data"].clone()
}

/// The faults this catches: introspection answering `null` (or another
/// field's text) for a description; a deprecated field reported as not
/// deprecated, without its reason, or listed when `includeDeprecated` is
/// not true; `specifiedByURL` of a scalar not answered.
#[test]
fn introspection_answers_what_is_said() {
    let schema = schema_of::<documented::Query>().unwrap();
    let data = ask(
        &schema,
        r#"{
          query: __type(name: "Query") { description fields { name description args { name description } } }
          account: __type(name: "Account") {
            description
            fields(includeDeprecated: true) { name description isDeprecated deprecationReason }
            current: fields { name }
            alsoCurrent: fields(includeDeprecated: false) { name }
          }
          found: __type(name: "Found") { kind description }
          token: __type(name: "Token") { description fields { description isDeprecated deprecationReason } }
          amount: __type(name: "Amount") { kind description specifiedByURL }
          int: __type(name: "Int") { description specifiedByURL }
        }"#,
    );
    assert_eq!(data["query"]["description"], "The queries of the service.\n\nRead-only.");
    let fields = data["query"]["fields"].as_array().unwrap();
    assert_eq!(
        fields[1],
        json!({
            "name": "accounts",
            "description": "Accounts by name.\n\nSorted by name.",
            "args": [
                { "name": "prefix", "description": "what the name starts with;\nmatched as written, `\"case\"` and all." },
                { "name": "firstFew", "description": "how many, 10 at most." },
            ],
        })
    );
    assert_eq!(
        fields[2],
        json!({
            "name": "search",
            "description": null,
            "args": [
                { "name": "text", "description": "but the attribute is what is kept." },
                { "name": "limit", "description": null },
            ],
        })
    );
    assert_eq!(fields[6], json!({ "name": "plain", "description": null, "args": [{ "name": "a", "description": null }] }));
    assert_eq!(
        data["account"],
        json!({
            "description": "An account.",
            "fields": [
                { "name": "id", "description": "The account's number.", "isDeprecated": false, "deprecationReason": null },
                {
                    "name": "name",
                    "description": "What it is called.\n\nShown as written: **not** unique, may hold \"quotes\" and a \\ backslash.",
                    "isDeprecated": false,
                    "deprecationReason": null,
                },
                { "name": "balance", "description": null, "isDeprecated": false, "deprecationReason": null },
                {
                    "name": "legacyName",
                    "description": "The name before it was a handle.",
                    "isDeprecated": true,
                    "deprecationReason": "use `name`",
                },
                { "name": "old", "description": null, "isDeprecated": true, "deprecationReason": "No longer supported" },
                { "name": "flag", "description": "Said by the attribute.", "isDeprecated": false, "deprecationReason": null },
            ],
            "current": [{ "name": "id" }, { "name": "name" }, { "name": "balance" }, { "name": "flag" }],
            "alsoCurrent": [{ "name": "id" }, { "name": "name" }, { "name": "balance" }, { "name": "flag" }],
        })
    );
    assert_eq!(data["found"], json!({ "kind": "UNION", "description": "What a search finds." }));
    assert_eq!(
        data["token"],
        json!({ "description": null, "fields": [{ "description": null, "isDeprecated": false, "deprecationReason": null }] })
    );
    assert_eq!(
        data["amount"],
        json!({
            "kind": "SCALAR",
            "description": "An amount, in the token's smallest unit.",
            "specifiedByURL": "https://example.org/amount",
        })
    );
    assert_eq!(data["int"], json!({ "description": null, "specifiedByURL": null }));

    // The same schema from its bytes says nothing, until it has its SDL.
    let mut loaded = GqlSchema::from_bytes(&schema.to_bytes().unwrap()).unwrap();
    let text = r#"{ __type(name: "Account") { description fields { name } } }"#;
    assert_eq!(ask(&loaded, text)["__type"]["description"], Value::Null);
    assert_eq!(ask(&loaded, text)["__type"]["fields"].as_array().unwrap().len(), 6);
    loaded.describe(DOCUMENTED_SDL).unwrap();
    assert_eq!(ask(&loaded, text), ask(&schema, text));
    assert_eq!(ask(&loaded, text)["__type"]["fields"].as_array().unwrap().len(), 4);
}

// ── The corpus ──────────────────────────────────────────────────────────────

/// The described schema for every client (`conformance/pql/`): the bytes
/// the service publishes (`described-schema.bin`, which say nothing), the
/// SDL written from them alone (`described-schema.bare.graphql`), the
/// service's own SDL with what it says (`described-schema.graphql`), and
/// introspection answered by a client that loaded the bytes and was given
/// that text (`described-introspection.json`: name, text, variables,
/// response). A client that reads descriptions from SDL reproduces all of
/// it. `PSIO_WRITE_FIXTURES=1` rewrites it.
///
/// The fault this catches: what this implementation writes or answers
/// changing without the other clients' vectors changing with it.
#[test]
fn the_described_corpus_is_the_recorded_one() {
    let schema = schema_of::<documented::Query>().unwrap();
    let bytes = schema.to_bytes().unwrap();
    let mut loaded = GqlSchema::from_bytes(&bytes).unwrap();
    let bare = to_sdl(&loaded);
    let sdl = to_sdl(&schema);
    loaded.describe(&sdl).unwrap();
    const STANDARD: &str = r#"query IntrospectionQuery {
  __schema {
    description
    types {
      kind name description specifiedByURL
      fields(includeDeprecated: true) { name description args { name description } isDeprecated deprecationReason }
    }
  }
}"#;
    let cases: &[(&str, &str)] = &[
        ("everything said", STANDARD),
        ("a type and its current fields", r#"{ __type(name: "Account") { description fields { name description isDeprecated } } }"#),
        (
            "deprecated fields when asked for",
            r#"{ __type(name: "Account") { all: fields(includeDeprecated: true) { name deprecationReason } current: fields(includeDeprecated: false) { name } } }"#,
        ),
        ("arguments", r#"{ __type(name: "Query") { fields { name args { name description } } } }"#),
        ("a scalar", r#"{ __type(name: "Amount") { kind name description specifiedByURL } }"#),
        ("a union", r#"{ __type(name: "Found") { kind description possibleTypes { name description } } }"#),
        ("a wrapped type has no description", r#"{ __type(name: "Query") { fields { type { description specifiedByURL ofType { description } } } } }"#),
    ];
    let rows: Vec<Value> = cases
        .iter()
        .map(|(name, text)| {
            let response = introspect(&loaded, text, &Variables::new());
            assert_eq!(response, introspect(&schema, text, &Variables::new()), "{name}");
            let parsed: Value = serde_json::from_str(&response).unwrap_or_else(|e| panic!("{name}: {e}"));
            assert!(parsed.get("errors").is_none(), "{name}: {response}");
            json!({ "name": name, "text": text, "variables": "{}", "response": response })
        })
        .collect();
    let text = serde_json::to_string_pretty(&rows).unwrap() + "\n";
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(format!("{dir}/described-schema.bin"), &bytes).unwrap();
        std::fs::write(format!("{dir}/described-schema.bare.graphql"), &bare).unwrap();
        std::fs::write(format!("{dir}/described-schema.graphql"), &sdl).unwrap();
        std::fs::write(format!("{dir}/described-introspection.json"), &text).unwrap();
    }
    assert_eq!(std::fs::read(format!("{dir}/described-schema.bin")).expect("described-schema.bin"), bytes);
    assert_eq!(std::fs::read_to_string(format!("{dir}/described-schema.bare.graphql")).unwrap(), bare);
    assert_eq!(std::fs::read_to_string(format!("{dir}/described-schema.graphql")).unwrap(), sdl);
    assert_eq!(std::fs::read_to_string(format!("{dir}/described-introspection.json")).unwrap(), text);
}

/// The SDL parser reads the rest of the schema definition language too,
/// though the model has none of it (a service's SDL may be edited, or come
/// from another implementation), and refuses what is not SDL. The fault:
/// `describe` failing on, or misreading, a text with an `enum`, an `input`,
/// an `interface` or a `schema` block in it.
#[test]
fn the_sdl_parser_reads_the_whole_definition_language() {
    let document = parse_schema(
        r#""s" schema @a { query: Q mutation: M }
interface Node implements & A & B @x(y: 1) { "the id" id: ID! }
type T implements Node { f("an arg" a: [Int!]! = [1] @d, b: String): [T] @deprecated }
enum Color @e { "red" RED GREEN @deprecated(reason: "no") }
input In { "x" x: Int = 1 @d y: [In!] }
union U @u = | A | B
union Empty
type Bare
scalar S"#,
    )
    .unwrap();
    let kinds: Vec<TypeKind> = document.definitions.iter().map(|d| d.kind).collect();
    use TypeKind::*;
    assert_eq!(kinds, [Schema, Interface, Object, Enum, Input, Union, Union, Object, Scalar]);
    assert_eq!(document.definitions[0].description.as_deref(), Some("s"));
    assert_eq!(document.definitions[0].fields.iter().map(|f| f.name.as_str()).collect::<Vec<_>>(), ["query", "mutation"]);
    assert_eq!(document.definitions[1].interfaces, ["A", "B"]);
    let f = &document.definitions[2].fields[0];
    assert_eq!(f.arguments[0].description.as_deref(), Some("an arg"));
    assert!(f.arguments[0].default.is_some() && f.arguments[1].default.is_none());
    assert_eq!(f.directives[0].name, "deprecated");
    let values: Vec<_> = document.definitions[3].fields.iter().map(|v| (v.name.as_str(), v.description.as_deref(), v.ty.is_none())).collect();
    assert_eq!(values, [("RED", Some("red"), true), ("GREEN", None, true)]);
    assert_eq!(document.definitions[5].members, ["A", "B"]);
    assert!(document.definitions[6].members.is_empty() && document.definitions[7].fields.is_empty());
    for not in ["type", "type T {", "type T { }", "type T { f }", "scalar", "union U = ", "directive @d on FIELD", "query { a }", "\"only a description\""] {
        assert!(parse_schema(not).is_err(), "{not}");
    }
    assert!(parse_schema("").unwrap().definitions.is_empty());
}
