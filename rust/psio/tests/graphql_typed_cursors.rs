//! Typed cursors: `Connection<T, C>` pages by a cursor that is the row's
//! key, not text. And the other half: a connection whose cursor is `String`
//! is, to the byte, what it was before the cursor was a parameter.

use psio::graphql::exec::{join_keys, type_key};
use psio::graphql::prepared::{self, Answer, Values};
use psio::graphql::service::answer;
use psio::graphql::{
    self, schema_of, to_sdl, Connection, Edge, FieldType, GqlSchema, Limits, ObjectType, Output, PageInfo, Query,
    Variables,
};
use psio::{GraphqlObject, PsszPack, PsszUnpack, ToPsszSchema};
use serde_json::{json, Value};

// ── A service that pages by key ─────────────────────────────────────────────

#[derive(Clone, Debug, PartialEq, GraphqlObject)]
struct Transfer {
    amount: u32,
    memo: String,
}

/// A key that is not an integer: eight bytes, declared a scalar.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, PsszPack, PsszUnpack, ToPsszSchema)]
#[psio(transparent)]
struct TransferKey {
    bytes: [u8; 8],
}
psio::graphql_scalar!(TransferKey);

/// The transfers there are: sequence numbers 10, 20, .. 50.
const SEQUENCES: [u64; 5] = [10, 20, 30, 40, 50];

fn transfer(sequence: u64) -> Transfer {
    Transfer { amount: sequence as u32 * 3, memo: format!("transfer {sequence}") }
}

struct Root;

#[psio::graphql_object(name = "Query")]
impl Root {
    /// The transfers after the one with sequence `after`, `first` at most.
    fn transfers(&self, first: Option<u32>, after: Option<u64>) -> Connection<Transfer, u64> {
        let rest: Vec<u64> = SEQUENCES.into_iter().filter(|sequence| after.is_none_or(|after| *sequence > after)).collect();
        let count = (first.unwrap_or(2) as usize).min(rest.len());
        Connection::new(
            rest[..count].iter().map(|sequence| (*sequence, transfer(*sequence))),
            rest.len() < SEQUENCES.len(),
            count < rest.len(),
        )
    }
    fn by_key(&self, before: Option<TransferKey>) -> Connection<Transfer, TransferKey> {
        let rows = SEQUENCES
            .into_iter()
            .map(|sequence| (TransferKey { bytes: sequence.to_be_bytes() }, transfer(sequence)))
            .filter(|(key, _)| before.is_none_or(|before| *key < before));
        Connection::new(rows, false, before.is_some())
    }
    /// A connection with a text cursor beside them: its types keep their names.
    fn named(&self) -> Connection<Transfer> {
        Connection::new(SEQUENCES.into_iter().take(1).map(|sequence| (format!("s{sequence}"), transfer(sequence))), false, true)
    }
}

const SDL: &str = r#"scalar UInt64

scalar TransferKey

type Query {
  "The transfers after the one with sequence `after`, `first` at most."
  transfers(first: Int, after: UInt64): TransferConnectionByUInt64!
  byKey(before: TransferKey): TransferConnectionByTransferKey!
  "A connection with a text cursor beside them: its types keep their names."
  named: TransferConnection!
}

type TransferConnectionByUInt64 {
  edges: [TransferEdgeByUInt64!]!
  pageInfo: PageInfoByUInt64!
  nodes: [Transfer!]!
}

type TransferEdgeByUInt64 {
  node: Transfer!
  cursor: UInt64!
}

type Transfer {
  amount: Int!
  memo: String!
}

type PageInfoByUInt64 {
  hasPreviousPage: Boolean!
  hasNextPage: Boolean!
  startCursor: UInt64
  endCursor: UInt64
}

type TransferConnectionByTransferKey {
  edges: [TransferEdgeByTransferKey!]!
  pageInfo: PageInfoByTransferKey!
  nodes: [Transfer!]!
}

type TransferEdgeByTransferKey {
  node: Transfer!
  cursor: TransferKey!
}

type PageInfoByTransferKey {
  hasPreviousPage: Boolean!
  hasNextPage: Boolean!
  startCursor: TransferKey
  endCursor: TransferKey
}

type TransferConnection {
  edges: [TransferEdge!]!
  pageInfo: PageInfo!
  nodes: [Transfer!]!
}

type TransferEdge {
  node: Transfer!
  cursor: String!
}

type PageInfo {
  hasPreviousPage: Boolean!
  hasNextPage: Boolean!
  startCursor: String
  endCursor: String
}
"#;

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn object<'s>(schema: &'s GqlSchema, name: &str) -> &'s ObjectType {
    schema.objects.iter().find(|object| object.name == name).unwrap_or_else(|| panic!("no type {name}"))
}

/// The scalar a field of `object` holds, through an optional.
fn leaf(object: &ObjectType, field: &str) -> String {
    match &object.field(field).unwrap().1.ty {
        FieldType::Leaf { name, .. } => name.clone(),
        FieldType::Option(inner) => match &**inner {
            FieldType::Leaf { name, .. } => format!("{name}?"),
            other => panic!("{other:?}"),
        },
        other => panic!("{other:?}"),
    }
}

// What the query below selects, as the PSSZ the answer is.
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct NodeAnswer {
    amount: u32,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct EdgeAnswer {
    cursor: u64,
    node: NodeAnswer,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct PageInfoAnswer {
    has_next_page: bool,
    start_cursor: Option<u64>,
    end_cursor: Option<u64>,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct PageAnswer {
    edges: Vec<EdgeAnswer>,
    page_info: PageInfoAnswer,
}
#[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
struct DataAnswer {
    transfers: PageAnswer,
}

const PAGE: &str = "query($first: Int, $after: UInt64) {
  transfers(first: $first, after: $after) { edges { cursor node { amount } } pageInfo { hasNextPage startCursor endCursor } }
}";

/// A connection with an integer cursor, end to end. The faults this
/// catches: a cursor that is still text anywhere (the schema's leaf, the
/// SDL, the `after` argument, the answer's bytes); type names that do not
/// say the cursor, or collide with those of the text connection in the same
/// schema; `Connection::new` not taking the cursor's type; a page that does
/// not follow from the last one's `endCursor`; an empty page that still
/// claims cursors.
#[test]
fn a_connection_pages_by_an_integer_cursor() {
    let schema = schema_of::<Root>().unwrap();
    let sdl = to_sdl(&schema);
    assert_eq!(sdl, SDL, "\n{sdl}");

    // The schema: the cursor is the leaf `UInt64`, eight bytes on the wire.
    let edge = object(&schema, "TransferEdgeByUInt64");
    assert_eq!(leaf(edge, "cursor"), "UInt64");
    assert_eq!(leaf(object(&schema, "PageInfoByUInt64"), "endCursor"), "UInt64?");
    assert_eq!(leaf(object(&schema, "TransferEdgeByTransferKey"), "cursor"), "TransferKey");
    assert_eq!(leaf(object(&schema, "TransferEdge"), "cursor"), "String");
    let transfers = object(&schema, "Query").field("transfers").unwrap().1;
    assert_eq!((transfers.args[1].name.as_str(), transfers.args[1].type_name.as_str(), transfers.args[1].optional), ("after", "UInt64", true));
    // And the published bytes hold it: a client that loads them compiles the same.
    let loaded = GqlSchema::from_bytes(&schema.to_bytes().unwrap()).unwrap();
    assert_eq!(to_sdl(&loaded), to_sdl(&schema.clone().undescribed()));

    // A compiled query with `after` as a literal of the cursor's type: the
    // 20 is in the argument's unit, not a string in the heap.
    let literal = Query::new(&loaded, "{ transfers(first: 2, after: 20) { edges { cursor } pageInfo { endCursor } } }", None, &Variables::new(), None).unwrap();
    assert_eq!(hex(&literal.pql), "700100000a0000000030060002001484001001000100011001000300");
    let body = graphql::service::request(&literal).unwrap();
    let response = literal.response_json(&loaded, None, &answer(&Root, &body, &Limits::default())).unwrap();
    assert_eq!(
        serde_json::from_str::<Value>(&response).unwrap(),
        json!({ "data": { "transfers": { "edges": [{ "cursor": 30 }, { "cursor": 40 }], "pageInfo": { "endCursor": 40 } } } })
    );
    // A cursor that is not one does not compile: nothing malformed is sent.
    let malformed = Query::new(&loaded, r#"{ transfers(after: "c1") { nodes { amount } } }"#, None, &Variables::new(), None);
    assert!(malformed.is_err());
    let malformed = Query::new(&loaded, "{ transfers(after: -1) { nodes { amount } } }", None, &Variables::new(), None);
    assert!(malformed.is_err());

    // Prepared once; each page asked with the cursor the last one ended at.
    let query = Query::prepare(&loaded, PAGE, None, &Variables::new(), None).unwrap();
    assert_eq!(query.parameters.iter().map(|p| (p.name.as_str(), p.type_name.as_str())).collect::<Vec<_>>(), [("first", "Int"), ("after", "UInt64")]);
    let page = |first: u32, after: Option<u64>| {
        let mut values = Values::new(2);
        values.value(&first);
        values.option(after.as_ref());
        let body = prepared::request(query.signature, &query.pql, &values.finish().unwrap());
        answer(&Root, &body, &Limits::default())
    };
    // The packed answer of the first page, byte for byte: each cursor is
    // the eight bytes of its u64, and `endCursor` an optional of the same.
    let first = page(2, None);
    assert_eq!(
        hex(&first),
        "004e000000040000000400000008000000080000002e0000000800000017000000090a0000000000000009041e00000009140000000000000009043c0000000301030b0a000000000000001400000000000000"
    );
    let mut seen = Vec::new();
    let mut after = None;
    let mut pages = 0;
    loop {
        let Answer::Data { data: Some(data), errors } = prepared::read::<DataAnswer>(&page(2, after)).unwrap() else {
            panic!("refused")
        };
        assert!(errors.is_empty());
        let PageAnswer { edges, page_info } = data.transfers;
        assert_eq!(page_info.start_cursor, edges.first().map(|edge| edge.cursor));
        assert_eq!(page_info.end_cursor, edges.last().map(|edge| edge.cursor));
        for edge in &edges {
            assert_eq!(edge.node.amount, edge.cursor as u32 * 3);
        }
        seen.extend(edges.iter().map(|edge| edge.cursor));
        pages += 1;
        if !page_info.has_next_page {
            break;
        }
        after = page_info.end_cursor;
        assert!(pages < 10);
    }
    assert_eq!(seen, SEQUENCES);
    assert_eq!(pages, 3);

    // Past the end: an empty page, with no cursors and nothing after it.
    let Answer::Data { data: Some(data), errors } = prepared::read::<DataAnswer>(&page(2, Some(50))).unwrap() else {
        panic!("refused")
    };
    assert!(errors.is_empty());
    assert_eq!(
        data.transfers,
        PageAnswer { edges: Vec::new(), page_info: PageInfoAnswer { has_next_page: false, start_cursor: None, end_cursor: None } }
    );
    // A cursor a client computed, that is no row's: the rows after it.
    let Answer::Data { data: Some(data), .. } = prepared::read::<DataAnswer>(&page(1, Some(35))).unwrap() else {
        panic!("refused")
    };
    assert_eq!(data.transfers.edges, [EdgeAnswer { cursor: 40, node: NodeAnswer { amount: 120 } }]);

    // A cursor that is a scalar of the service's own: the same, by its type.
    let by_key = Query::prepare(
        &loaded,
        "query($before: TransferKey) { byKey(before: $before) { edges { cursor } pageInfo { hasNextPage endCursor } } }",
        None,
        &Variables::new(),
        None,
    )
    .unwrap();
    #[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
    struct KeyEdge {
        cursor: TransferKey,
    }
    #[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
    struct KeyPageInfo {
        has_next_page: bool,
        end_cursor: Option<TransferKey>,
    }
    #[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
    struct KeyPage {
        edges: Vec<KeyEdge>,
        page_info: KeyPageInfo,
    }
    #[derive(Debug, PartialEq, PsszPack, PsszUnpack)]
    struct KeyData {
        by_key: KeyPage,
    }
    let key = |sequence: u64| TransferKey { bytes: sequence.to_be_bytes() };
    let mut values = Values::new(1);
    values.value(&key(30));
    let body = prepared::request(by_key.signature, &by_key.pql, &values.finish().unwrap());
    let Answer::Data { data: Some(data), .. } = prepared::read::<KeyData>(&answer(&Root, &body, &Limits::default())).unwrap()
    else {
        panic!("refused")
    };
    assert_eq!(data.by_key.edges, [KeyEdge { cursor: key(10) }, KeyEdge { cursor: key(20) }]);
    assert_eq!(data.by_key.page_info, KeyPageInfo { has_next_page: true, end_cursor: Some(key(20)) });
}

/// The naming scheme, on its own: `By<scalar>` after the name a text
/// cursor gives, and nothing for `String` or `str`. The fault: a suffix for
/// the text cursor (every existing schema's type names would change), or
/// none for another (two connections of one node type would be one name).
#[test]
fn the_names_say_the_cursor_unless_it_is_text() {
    let name = |name: std::borrow::Cow<'static, str>| name.into_owned();
    assert_eq!(name(<Connection<Transfer> as Output>::type_name()), "TransferConnection");
    assert_eq!(name(<Connection<Transfer, String> as Output>::type_name()), "TransferConnection");
    assert_eq!(name(<Connection<Transfer, &str> as Output>::type_name()), "TransferConnection");
    assert_eq!(name(<Edge<Transfer> as Output>::type_name()), "TransferEdge");
    assert_eq!(name(<PageInfo as Output>::type_name()), "PageInfo");
    assert_eq!(name(<PageInfo<String> as Output>::type_name()), "PageInfo");
    assert_eq!(name(<Connection<Transfer, u64> as Output>::type_name()), "TransferConnectionByUInt64");
    assert_eq!(name(<Edge<Transfer, u64> as Output>::type_name()), "TransferEdgeByUInt64");
    assert_eq!(name(<PageInfo<u64> as Output>::type_name()), "PageInfoByUInt64");
    assert_eq!(name(<PageInfo<u32> as Output>::type_name()), "PageInfoByInt");
    assert_eq!(name(<PageInfo<i64> as Output>::type_name()), "PageInfoByInt64");
    assert_eq!(name(<PageInfo<TransferKey> as Output>::type_name()), "PageInfoByTransferKey");
    assert_eq!(name(<Connection<&Transfer, TransferKey> as Output>::type_name()), "TransferConnectionByTransferKey");
    // The names are stable: the same every time they are asked.
    assert_eq!(<PageInfo<u64> as Output>::type_name(), <PageInfo<u64> as Output>::type_name());
}

// ── Text cursors: unchanged ─────────────────────────────────────────────────

// The node type of the prepared corpus (`graphql_prepared.rs`), as far as
// the connection types go: they do not depend on its fields.
#[derive(Clone, Debug, GraphqlObject)]
struct Item {
    id: u32,
}

struct Paged;

#[psio::graphql_object(name = "Query")]
impl Paged {
    // Written as existing services write it: no cursor type anywhere.
    fn page(&self, first: Option<u32>, after: Option<String>) -> Connection<Item> {
        let start = after.and_then(|c| c.strip_prefix('c').and_then(|n| n.parse::<u32>().ok())).map_or(0, |n| n + 1);
        Connection::new((start..start + first.unwrap_or(2)).map(|i| (format!("c{i}"), Item { id: i })), start > 0, true)
    }
}

// What the service `Paged` above published and answered at psio fe1b43a,
// the commit before the cursor was a parameter (recorded by running this
// service's code there): its schema bytes, its SDL, one request made of a
// prepared query and the answer to it, and the key of `PageInfo`.
const BEFORE_SCHEMA: &str = concat!(
    "18000000180000002301000081040000000000008104000081040000180000001800000028000000280000002800000028000000030100000c000000",
    "0c0000000c0000000c000000100000003100000080000000a10000000c0000000c0000000e0000001d00000040300400000004000000080520000000",
    "000c0000000c0000000e0000004b000000403104000000040000000b08000000080000002c0000000400000004000000030400000004000000040000",
    "00040000000d04000000040000004032757466380c0000000c0000000e0000001d00000040320400000004000000080508000000000c0000000c0000",
    "000e00000036000000403304000000040000000b080000000800000017000000040000000400000008050100000000626f6f6c0100000014000000ad",
    "0000003e010000bf0100001002000008000000080000000d0000005175657279040000001400000014000000180000001d00000028eae21700685a01",
    "70616765010100000008000000340000000d0000000d000000120000002500000001666972737404000000040000000d04000000040000004030496e",
    "740d0000000d000000120000002500000001616674657204000000040000000d04000000040000004031537472696e67080000000800000016000000",
    "4974656d436f6e6e656374696f6e0c0000002f000000540000001400000014000000190000001f0000003b341c2e90c3583265646765730401020000",
    "0014000000140000001c00000021000000c150d1244ac10c0570616765496e666f01040000001400000014000000190000001f000000e4b15e245ab9",
    "69a36e6f6465730401030000000800000008000000100000004974656d4564676508000000290000001400000014000000180000001d0000002b38d4",
    "f01fdacaa36e6f6465010300000014000000140000001a00000040000000877da6b8068e36aa637572736f720008000000080000000e000000537472",
    "696e6704000000040000000d0400000004000000403108000000080000000c0000004974656d04000000140000001400000016000000390000008737",
    "1ed8d1c8bbac69640008000000080000000b000000496e7404000000040000000d040000000400000040300800000008000000100000005061676549",
    "6e666f100000005e000000a8000000f20000001400000014000000230000004a000000513faa90999b85ad68617350726576696f7573506167650008",
    "000000080000000f000000426f6f6c65616e04000000040000000d0400000004000000403314000000140000001f000000460000009e638892b893a5",
    "676861734e657874506167650008000000080000000f000000426f6f6c65616e04000000040000000d0400000004000000403314000000140000001f",
    "00000046000000566a3c6eb3b028747374617274437572736f72030008000000080000000e000000537472696e6704000000040000000d0400000004",
    "000000403114000000140000001d000000440000008f4ab0d3dde5f879656e64437572736f72030008000000080000000e000000537472696e670400",
    "0000040000000d0400000004000000403104000000040000000d04000000040000004031",
);
const BEFORE_SDL: &str = "type Query {\n  page(first: Int, after: String): ItemConnection!\n}\n\ntype ItemConnection {\n  edges: [ItemEdge!]!\n  pageInfo: PageInfo!\n  nodes: [Item!]!\n}\n\ntype ItemEdge {\n  node: Item!\n  cursor: String!\n}\n\ntype Item {\n  id: Int!\n}\n\ntype PageInfo {\n  hasPreviousPage: Boolean!\n  hasNextPage: Boolean!\n  startCursor: String\n  endCursor: String\n}\n";
const BEFORE_REQUEST: &str = "cb35a3eb6a29cb62700100021300000000300f00000301870010040001000010010000000110040000000100020003000210010000000000000000000000020006000a000200000002006331";
const BEFORE_ANSWER: &str = "006c00000004000000040000000c0000000c0000003a0000004e000000080000001b00000008000000080000000a0000006332040200000008000000080000000a000000633304030000000a00000001010a0000000d000000016332016333080000000d00000004020000000403000000";
const BEFORE_PAGE_INFO_KEY: u64 = 0x29ccad71bda18e2;

/// The twins case for `PageInfo` (gofractally/psibase#3105): the type as
/// this library publishes it for a text cursor is
/// `conformance/pql/page-info.graphql`, member for member and in that
/// order. The C++ library is held to the same file
/// (`cpp/tests/graphql_pql_tests.cpp`), so the two cannot drift apart:
/// a member's place is its slot in a compiled query and part of the
/// schema's bytes. (`PageInfo` alone: the connection types are not yet the
/// same in the two libraries.)
#[test]
fn page_info_is_the_shared_one() {
    let sdl = to_sdl(&schema_of::<Paged>().unwrap());
    let from = sdl.find("type PageInfo {\n").expect("PageInfo in the SDL");
    let block = &sdl[from..];
    let block = &block[..block.find("}\n").expect("the end of PageInfo") + 2];
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/page-info.graphql");
    assert_eq!(block, std::fs::read_to_string(path).expect("conformance/pql/page-info.graphql"));
    // The same from the type itself: its slots, in order.
    let schema = schema_of::<Paged>().unwrap();
    let names: Vec<&str> = object(&schema, "PageInfo").slots.iter().flatten().map(|f| f.name.as_str()).collect();
    assert_eq!(names, ["hasPreviousPage", "hasNextPage", "startCursor", "endCursor"]);
}

const PAGE_TEXT: &str = "query($first: Int, $after: String) { page(first: $first, after: $after) { edges { cursor node { id } } pageInfo { hasPreviousPage hasNextPage startCursor endCursor } nodes { id } } }";

/// A connection whose cursor is `String` is what it was: the same published
/// schema, SDL, prepared query, signature and answer, byte for byte, as the
/// same service gave before the cursor was a parameter; and the same
/// connection types as the repo's own vectors have
/// (`conformance/pql/prepared-schema.bin`, which every client and the C++
/// service are tested against).
///
/// The faults this catches: the cursor parameter reaching a text
/// connection's names (a suffix), its fields' signatures (the text of the
/// field's type is now `C`, `Option<C>`, `Vec<Edge<T, C>>`, `PageInfo<C>`:
/// hashed as written, every prepared query that pages would be answered
/// "compiled for other definitions"), its key, or its encoding.
#[test]
fn a_text_cursor_connection_is_byte_for_byte_what_it_was() {
    let schema = schema_of::<Paged>().unwrap();
    assert!(!schema.is_described());
    assert_eq!(hex(&schema.to_bytes().unwrap()), BEFORE_SCHEMA);
    assert_eq!(to_sdl(&schema), BEFORE_SDL);
    let query = Query::prepare(&schema, PAGE_TEXT, None, &Variables::new(), None).unwrap();
    let variables = graphql::variables_from_json(r#"{"first":2,"after":"c1"}"#).unwrap();
    let body = query.request(&schema, &variables, None).unwrap();
    // (The request starts with the query's signature.)
    assert_eq!(hex(&body), BEFORE_REQUEST);
    assert_eq!(hex(&answer(&Paged, &body, &Limits::default())), BEFORE_ANSWER);
    // The keys: the type's path and the node's key, and no more. (The
    // node's key has the test's own name in it, so only `PageInfo`'s is a
    // number recorded before.)
    assert_eq!(<PageInfo as Output>::KEY, BEFORE_PAGE_INFO_KEY);
    assert_eq!(<PageInfo as Output>::KEY, type_key("psio::graphql::connection::PageInfo"));
    let with_node = |path: &str| join_keys(&[type_key(path), <Item as Output>::KEY]);
    assert_eq!(<Connection<Item> as Output>::KEY, with_node("psio::graphql::connection::Connection"));
    assert_eq!(<Edge<Item> as Output>::KEY, with_node("psio::graphql::connection::Edge"));
    // Naming the default changes nothing; another cursor is another type.
    assert_eq!(<Connection<Item, String> as Output>::KEY, <Connection<Item> as Output>::KEY);
    assert_ne!(<Connection<Item, u64> as Output>::KEY, <Connection<Item> as Output>::KEY);
    assert_ne!(<PageInfo<u64> as Output>::KEY, <PageInfo as Output>::KEY);
    assert_ne!(<PageInfo<u64> as Output>::KEY, <PageInfo<u32> as Output>::KEY);

    // The repo's vectors: the connection types of the recorded corpus
    // schema are the ones built today, field for field and signature for
    // signature, and a query prepared against either has the same
    // signature (the fold of the signatures of `page`, `edges`, `cursor`,
    // `pageInfo` and its fields; `page` is in another slot there, so the
    // query's bytes differ in that unit).
    let dir = format!("{}/../../conformance/pql", env!("CARGO_MANIFEST_DIR"));
    let recorded = GqlSchema::from_bytes(&std::fs::read(format!("{dir}/prepared-schema.bin")).unwrap()).unwrap();
    for name in ["ItemConnection", "ItemEdge", "PageInfo"] {
        assert_eq!(fields(&recorded, name), fields(&schema, name), "{name}");
    }
    let text = "query($first: Int, $after: String) { page(first: $first, after: $after) { edges { cursor } pageInfo { hasPreviousPage hasNextPage startCursor endCursor } } }";
    let against_recorded = Query::prepare(&recorded, text, None, &Variables::new(), None).unwrap();
    let against_today = Query::prepare(&schema, text, None, &Variables::new(), None).unwrap();
    assert_eq!(against_recorded.signature, against_today.signature);
    assert_eq!(against_recorded.keys, against_today.keys);
}

/// The fields of the type `name`: each one's name, signature and type (an
/// object by its name: its index differs between two schemas).
fn fields(schema: &GqlSchema, name: &str) -> Vec<(String, u64, String)> {
    let described = |field: &graphql::Field| {
        let mut ty = &field.ty;
        let mut shape = String::new();
        loop {
            match ty {
                FieldType::Option(inner) => {
                    shape.push('?');
                    ty = inner;
                }
                FieldType::List(inner) => {
                    shape.push('*');
                    ty = inner;
                }
                // (Its wire type is a reference into each schema's own types.)
                FieldType::Leaf { name, .. } => break format!("{shape}{name}"),
                FieldType::Object(index) => break format!("{shape}object {}", schema.objects[*index as usize].name),
                FieldType::Union(_) => panic!("a union"),
            }
        }
    };
    object(schema, name)
        .slots
        .iter()
        .map(|slot| {
            let field = slot.as_ref().unwrap();
            assert!(field.args.is_empty());
            (field.name.clone(), field.signature, described(field))
        })
        .collect()
}

// ── The corpus ──────────────────────────────────────────────────────────────

/// Typed cursors for every client (`conformance/pql/`): the schema of the
/// service above (`cursor-schema.bin`, `cursor-schema.graphql` its SDL
/// from the bytes) and `cursors.json`, rows as in `prepared.json`: per
/// query its text, its bytes, signature and parameters, the text it is
/// written back as, and per call the variables, the request, the service's
/// answer and the GraphQL response. `PSIO_WRITE_FIXTURES=1` rewrites it.
///
/// The fault this catches: a client that takes a cursor for text (packs
/// `after` as a string, reads `cursor` as one), or a change here to what a
/// typed connection is on the wire, without the vectors changing.
#[test]
fn the_cursor_corpus_is_the_recorded_one() {
    let bytes = schema_of::<Root>().unwrap().to_bytes().unwrap();
    let schema = GqlSchema::from_bytes(&bytes).unwrap();
    const KEYED: &str = "query($before: TransferKey) { byKey(before: $before) { edges { cursor node { memo } } pageInfo { hasNextPage startCursor endCursor } } }";
    const TEXT: &str = "{ named { edges { cursor } pageInfo { endCursor } } }";
    const LITERAL: &str = "{ transfers(first: 1, after: 18446744073709551615) { nodes { amount } pageInfo { hasPreviousPage endCursor } } }";
    let cases: &[(&str, &str, &[&str])] = &[
        (
            "an integer cursor",
            PAGE,
            &[
                r#"{}"#,
                r#"{"first":2}"#,
                r#"{"first":2,"after":20}"#,
                r#"{"first":2,"after":40}"#,
                r#"{"first":2,"after":50}"#,
                r#"{"first":1,"after":35}"#,
                r#"{"after":null}"#,
                r#"{"first":5,"after":"18446744073709551615"}"#,
            ],
        ),
        ("a cursor that is a scalar of the service", KEYED, &[r#"{}"#, r#"{"before":"000000000000001e"}"#, r#"{"before":"0000000000000000"}"#]),
        ("a text cursor beside them", TEXT, &[r#"{}"#]),
        ("a cursor written in the query", LITERAL, &[r#"{}"#]),
    ];
    let mut queries = Vec::new();
    for (name, text, calls) in cases {
        let query = Query::prepare(&schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{name}: {e}"));
        let written = graphql::to_graphql(&schema, &query, None).unwrap();
        let parameters: Vec<Value> = query
            .parameters
            .iter()
            .map(|p| json!({ "name": p.name, "type": p.type_name, "required": p.required, "nullable": p.nullable, "default": p.default.is_some() }))
            .collect();
        let calls: Vec<Value> = calls
            .iter()
            .map(|call| {
                let body = query.request(&schema, &graphql::variables_from_json(call).unwrap(), None).unwrap_or_else(|e| panic!("{name} {call}: {e}"));
                let reply = answer(&Root, &body, &Limits::default());
                assert_eq!(reply[0], 0, "{name} {call}");
                json!({ "variables": call, "request": hex(&body), "answer": hex(&reply), "response": query.response_json(&schema, None, &reply).unwrap() })
            })
            .collect();
        queries.push(json!({
            "name": name, "text": text, "bound": "{}", "query": hex(&query.pql), "signature": hex(&query.signature.to_le_bytes()),
            "parameters": parameters, "graphql": written, "calls": calls,
        }));
    }
    // A cursor that is not of the cursor's type is not sent.
    let page = Query::prepare(&schema, PAGE, None, &Variables::new(), None).unwrap();
    for refused in [r#"{"after":"c1"}"#, r#"{"after":-1}"#, r#"{"after":1.5}"#] {
        assert!(page.request(&schema, &graphql::variables_from_json(refused).unwrap(), None).is_err(), "{refused}");
    }
    let text = serde_json::to_string_pretty(&json!({ "queries": queries })).unwrap() + "\n";
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(format!("{dir}/cursor-schema.bin"), &bytes).unwrap();
        std::fs::write(format!("{dir}/cursor-schema.graphql"), to_sdl(&schema)).unwrap();
        std::fs::write(format!("{dir}/cursors.json"), &text).unwrap();
    }
    assert_eq!(std::fs::read(format!("{dir}/cursor-schema.bin")).expect("cursor-schema.bin"), bytes);
    assert_eq!(std::fs::read_to_string(format!("{dir}/cursor-schema.graphql")).unwrap(), to_sdl(&schema));
    assert_eq!(std::fs::read_to_string(format!("{dir}/cursors.json")).unwrap(), text);
}
