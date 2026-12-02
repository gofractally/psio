//! A client with one prepared query, the way a client plugin has it: the
//! query is compiled when this file is, against the schema file the service
//! publishes; at run time there is a constant, a struct of variables that
//! packs a request, and structs that decode the answer.

mod holdings_service;

use holdings_service::AccountNumber;
use psio::graphql::service::answer;
use psio::graphql::Limits;

psio_pql_macros::pql_query! {
    pub mod holdings,
    schema = "tests/holdings-schema.bin",
    scalars(AccountNumber = crate::holdings_service::AccountNumber),
    query = r#"
        query($user: AccountNumber!, $first: Int = 25, $after: String) {
          holdings(user: $user, first: $first, after: $after) {
            edges { node { token { id precision } balance } cursor }
            pageInfo { hasNextPage endCursor }
          }
        }"#,
}

/// The transport: here, the service in this process.
fn post(body: &[u8]) -> Vec<u8> {
    answer(&holdings_service::Query, body, &Limits::default())
}

#[test]
fn a_typed_client_asks_and_reads_without_a_parser() {
    let alice = AccountNumber { value: 7 };
    // The first page: the default page size is in the query.
    let body = holdings::Variables { user: alice, first: None, after: None }.request().unwrap();
    assert_eq!(body.len(), 8 + holdings::PQL.len() + 2 + 2 * 3 + 8, "the query and one 8-byte value");
    let holdings::Answer::Data { data: Some(data), errors } = holdings::read(&post(&body)).unwrap() else { panic!("refused") };
    assert!(errors.is_empty());
    let page = data.holdings.expect("a page");
    assert_eq!(page.edges.len(), 25);
    assert_eq!(page.edges[3].node.token.id, 3u32);
    assert_eq!(page.edges[3].node.token.precision, 3u8);
    assert_eq!(page.edges[3].node.balance, "3007.0003");
    assert_eq!(page.edges[3].cursor, "3");
    assert!(page.page_info.has_next_page);
    assert_eq!(page.page_info.end_cursor.as_deref(), Some("24"));

    // The next page, by the cursor: only the values differ in the request.
    let next = holdings::Variables { user: alice, first: Some(10), after: page.page_info.end_cursor.clone() };
    let next_body = next.request().unwrap();
    assert_eq!(next_body[..8 + holdings::PQL.len()], body[..8 + holdings::PQL.len()]);
    let holdings::Answer::Data { data: Some(data), .. } = holdings::read(&post(&next_body)).unwrap() else { panic!("refused") };
    let page = data.holdings.unwrap();
    assert_eq!(page.edges.len(), 10);
    assert_eq!(page.edges[0].node.token.id, 25);

    // The page size is the request's, and the service's cap holds.
    let all = holdings::Variables { user: alice, first: Some(1_000_000), after: None }.request().unwrap();
    let holdings::Answer::Data { data: Some(data), .. } = holdings::read(&post(&all)).unwrap() else { panic!("refused") };
    assert_eq!(data.holdings.unwrap().edges.len(), holdings_service::PAGE_CAP as usize);

    // A field error: the field is `None`, and the error says where.
    let nobody = holdings::Variables { user: AccountNumber { value: 0 }, first: None, after: None }.request().unwrap();
    let holdings::Answer::Data { data: Some(data), errors } = holdings::read(&post(&nobody)).unwrap() else { panic!("refused") };
    assert_eq!(data.holdings, None);
    assert_eq!(errors.len(), 1);
    assert_eq!(errors[0].message, "no such account");
    assert_eq!(holdings::path(&errors[0]), "holdings");
}

#[test]
fn the_constant_is_the_query_the_compiler_makes() {
    let schema = psio::graphql::GqlSchema::from_bytes(&std::fs::read(holdings_service::SCHEMA_FILE).unwrap()).unwrap();
    let prepared = psio::graphql::Query::prepare(&schema, holdings::TEXT, None, &psio::graphql::Variables::new(), None).unwrap();
    assert_eq!(holdings::PQL, prepared.pql);
    assert_eq!(holdings::SIGNATURE, prepared.signature);
    assert_eq!(holdings::PARAMETERS, 3);
    // The typed values are the bytes the schema-driven client writes. (It
    // needs the scalar's text form to read "7"; the typed one has the type.)
    let mut handlers = psio::pssz::dynamic::CustomHandlers::new();
    handlers.add(
        "AccountNumber",
        |bytes: &[u8]| Ok(u64::from_le_bytes(bytes.try_into().map_err(|_| psio::pssz::PsszError::new("AccountNumber"))?).to_string()),
        |text: &str| Ok(text.parse::<u64>().map_err(|_| psio::pssz::PsszError::new("AccountNumber"))?.to_le_bytes().to_vec()),
    );
    let values = psio::graphql::variables_from_json(r#"{"user": "7", "first": 10, "after": "24"}"#).unwrap();
    let typed = holdings::Variables { user: AccountNumber { value: 7 }, first: Some(10), after: Some("24".into()) };
    assert_eq!(typed.request().unwrap(), prepared.request(&schema, &values, Some(&handlers)).unwrap());
    // And what the typed reader decodes is what the JSON reader writes.
    let reply = post(&typed.request().unwrap());
    let json = prepared.response_json(&schema, Some(&handlers), &reply).unwrap();
    let holdings::Answer::Data { data: Some(data), .. } = holdings::read(&reply).unwrap() else { panic!("refused") };
    let page = data.holdings.unwrap();
    assert!(json.contains(&format!("\"balance\":\"{}\"", page.edges[9].node.balance)), "{json}");
    assert_eq!(json.matches("\"cursor\"").count(), page.edges.len());
}

#[test]
fn a_service_that_changed_refuses_the_constant() {
    // The same query against a service whose `holdings` takes other
    // arguments: its signature differs, and nothing is read as something else.
    struct Changed;
    #[psio::graphql_object(name = "Query")]
    impl Changed {
        fn holdings(&self, user: u64, first: Option<i32>, after: Option<String>) -> Option<psio::graphql::Connection<holdings_service::Holding>> {
            let _ = (user, first, after);
            None
        }
    }
    let body = holdings::Variables { user: AccountNumber { value: 7 }, first: None, after: None }.request().unwrap();
    assert_eq!(holdings::read(&answer(&Changed, &body, &Limits::default())).unwrap(), holdings::Answer::OtherDefinitions);
}
