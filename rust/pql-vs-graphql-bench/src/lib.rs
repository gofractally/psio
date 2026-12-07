//! One query service, answered three ways.
//!
//! The data ([`Data`]) and the resolvers' logic (its methods) are written
//! once. Each engine gets a query root that calls them:
//!
//! * `pql` — [`PqlQuery`], `#[psio::graphql_object]`: pql request in, PSSZ
//!   answer out ([`serve_pql`]);
//! * `text` — the same root through `psio::graphql::run`: GraphQL text in,
//!   JSON out, compiled to pql inside the service ([`serve_text`]);
//! * `agql` — [`AgQuery`], async-graphql's `#[Object]`: GraphQL text in,
//!   JSON out ([`serve_agql`]).
//!
//! The record types derive both `psio::GraphqlObject` and
//! `async_graphql::SimpleObject`, each under its feature.

#[cfg(any(feature = "pql", feature = "agql"))]
use std::sync::Arc;

/// A row of 20 fields, shaped like a token record.
#[derive(Clone, Debug, PartialEq)]
#[cfg_attr(feature = "pql", derive(psio::GraphqlObject))]
#[cfg_attr(feature = "agql", derive(async_graphql::SimpleObject))]
pub struct Row {
    pub id: u32,
    pub owner: String,
    pub name: String,
    pub symbol: Option<String>,
    pub precision: u8,
    pub balance: String,
    pub supply: u64,
    pub issued: u64,
    pub burned: u64,
    pub max_supply: u64,
    pub nft_id: u32,
    pub flags: u32,
    pub frozen: bool,
    pub transferable: bool,
    pub created: u32,
    pub updated: u32,
    pub memo: String,
    pub icon_hash: Option<String>,
    pub score: i32,
    pub ratio: f64,
}

#[derive(Clone, Debug, PartialEq)]
#[cfg_attr(feature = "pql", derive(psio::GraphqlObject))]
#[cfg_attr(feature = "agql", derive(async_graphql::SimpleObject))]
pub struct Member {
    pub id: u32,
    pub name: String,
    pub score: i32,
    pub active: bool,
}

#[derive(Clone, Debug, PartialEq)]
#[cfg_attr(feature = "pql", derive(psio::GraphqlObject))]
#[cfg_attr(feature = "agql", derive(async_graphql::SimpleObject))]
pub struct Group {
    pub id: u32,
    pub name: String,
    pub members: Vec<Member>,
}

/// How many rows the service holds.
pub const ROWS: u32 = 1000;
/// The most rows a page or a list has, whatever a request asks.
pub const PAGE_CAP: i32 = 100;

/// What the service serves: rows in memory, built once.
pub struct Data {
    pub rows: Vec<Row>,
    pub groups: Vec<Group>,
}

impl Data {
    pub fn new() -> Self {
        let rows = (0..ROWS)
            .map(|i| Row {
                id: i,
                owner: format!("owner{}", i % 37),
                name: format!("token-{i}"),
                symbol: (i % 2 == 0).then(|| format!("T{i}")),
                precision: (i % 9) as u8,
                balance: format!("{}.{:04}", u64::from(i) * 1000 + 7, i),
                supply: u64::from(i) * 1_000_003,
                issued: u64::from(i) * 2_000_003,
                burned: u64::from(i) * 17,
                max_supply: 1 << 40,
                nft_id: i + 5000,
                flags: i % 8,
                frozen: i % 5 == 0,
                transferable: i % 3 != 0,
                created: 1_795_000_000 + i,
                updated: 1_795_342_530 + i,
                memo: format!("memo for the token number {i}"),
                icon_hash: (i % 4 == 0).then(|| format!("{:064x}", u64::from(i) * 0x9e37_79b9)),
                score: i as i32 - 500,
                ratio: f64::from(i) * 0.25,
            })
            .collect();
        let groups = (0..100u32)
            .map(|g| Group {
                id: g,
                name: format!("group-{g}"),
                members: (0..10u32)
                    .map(|m| Member { id: g * 10 + m, name: format!("member-{g}-{m}"), score: (g * 7 + m) as i32 - 300, active: m % 2 == 0 })
                    .collect(),
            })
            .collect();
        Self { rows, groups }
    }

    // The resolvers, once: each root calls these.

    pub fn row(&self, id: u32) -> Option<&Row> {
        self.rows.get(id as usize)
    }

    pub fn rows(&self, first: i32) -> &[Row] {
        &self.rows[..first.clamp(0, PAGE_CAP) as usize]
    }

    pub fn groups(&self, first: i32) -> &[Group] {
        &self.groups[..(first.clamp(0, PAGE_CAP) as usize).min(self.groups.len())]
    }

    /// The rows of a page (`first` of them, 25 unless said, after the
    /// cursor `after`), and whether rows come before and after it. A row's
    /// cursor is its id in decimal.
    pub fn page(&self, first: Option<i32>, after: Option<&str>) -> (&[Row], bool, bool) {
        let total = self.rows.len();
        let start = after.and_then(|cursor| cursor.parse::<usize>().ok()).map_or(0, |n| n + 1).min(total);
        let count = first.unwrap_or(25).clamp(0, PAGE_CAP) as usize;
        let end = (start + count).min(total);
        (&self.rows[start..end], start > 0, end < total)
    }
}

impl Default for Data {
    fn default() -> Self {
        Self::new()
    }
}

// ── pql (and GraphQL text through psio) ─────────────────────────────────────

#[cfg(feature = "pql")]
pub struct PqlQuery(pub Arc<Data>);

#[cfg(feature = "pql")]
#[psio::graphql_object(name = "Query")]
impl PqlQuery {
    pub fn row(&self, id: u32) -> Option<&Row> {
        self.0.row(id)
    }
    pub fn rows(&self, first: i32) -> &[Row] {
        self.0.rows(first)
    }
    pub fn page(&self, first: Option<i32>, after: Option<String>) -> psio::graphql::Connection<&Row> {
        let (rows, before, more) = self.0.page(first, after.as_deref());
        psio::graphql::Connection::new(rows.iter().map(|row| (row.id.to_string(), row)), before, more)
    }
    pub fn groups(&self, first: i32) -> &[Group] {
        self.0.groups(first)
    }
}

/// pql request in, PSSZ answer out.
#[cfg(feature = "pql")]
pub fn serve_pql(root: &PqlQuery, body: &[u8]) -> Vec<u8> {
    psio::graphql::service::answer(root, body, &psio::graphql::Limits::default())
}

/// GraphQL text in, JSON out, through psio: the text is compiled to pql,
/// executed, and the answer written as JSON. `schema` is
/// `psio::graphql::schema_of::<PqlQuery>()`.
#[cfg(feature = "text")]
pub fn serve_text(root: &PqlQuery, schema: &psio::graphql::GqlSchema, text: &str) -> String {
    psio::graphql::run(root, schema, text, &psio::graphql::Variables::new(), None)
}

// ── GraphQL text through async-graphql ──────────────────────────────────────

#[cfg(feature = "agql")]
pub struct AgQuery(pub Arc<Data>);

#[cfg(feature = "agql")]
#[async_graphql::Object(name = "Query")]
impl AgQuery {
    async fn row(&self, id: u32) -> Option<&Row> {
        self.0.row(id)
    }
    async fn rows(&self, first: i32) -> &[Row] {
        self.0.rows(first)
    }
    async fn page(&self, first: Option<i32>, after: Option<String>) -> async_graphql::connection::Connection<String, &Row> {
        let (rows, before, more) = self.0.page(first, after.as_deref());
        let mut page = async_graphql::connection::Connection::new(before, more);
        page.edges.extend(rows.iter().map(|row| async_graphql::connection::Edge::new(row.id.to_string(), row)));
        page
    }
    async fn groups(&self, first: i32) -> &[Group] {
        self.0.groups(first)
    }
}

#[cfg(feature = "agql")]
pub type AgSchema = async_graphql::Schema<AgQuery, async_graphql::EmptyMutation, async_graphql::EmptySubscription>;

#[cfg(feature = "agql")]
pub fn ag_schema(data: Arc<Data>) -> AgSchema {
    async_graphql::Schema::build(AgQuery(data), async_graphql::EmptyMutation, async_graphql::EmptySubscription).finish()
}

/// A future that never waits, run to its value: the resolvers here read
/// memory, as a psibase service's read its tables synchronously.
#[cfg(feature = "agql")]
pub fn now<F: std::future::Future>(future: F) -> F::Output {
    let mut future = std::pin::pin!(future);
    let mut context = std::task::Context::from_waker(std::task::Waker::noop());
    match future.as_mut().poll(&mut context) {
        std::task::Poll::Ready(value) => value,
        std::task::Poll::Pending => panic!("a resolver waited"),
    }
}

/// GraphQL text in, JSON out, through async-graphql.
#[cfg(feature = "agql")]
pub fn serve_agql(schema: &AgSchema, text: &str) -> String {
    let response = now(schema.execute(async_graphql::Request::new(text)));
    serde_json::to_string(&response).expect("a response is JSON")
}

// ── The service as a wasm module (the size builds) ──────────────────────────
//
// `buffer(len)` is where the host writes a request; `pql(len)` /
// `graphql(len)` answer it into the buffer and return the answer's length.
// As in a psibase service, nothing is kept between calls: the text paths
// build their schema for each request.

#[cfg(target_family = "wasm")]
mod module {
    #[allow(unused_imports)]
    use super::*;

    static mut BUFFER: Vec<u8> = Vec::new();

    #[no_mangle]
    pub extern "C" fn buffer(len: usize) -> *mut u8 {
        #[allow(static_mut_refs)]
        unsafe {
            BUFFER = vec![0; len];
            BUFFER.as_mut_ptr()
        }
    }

    #[allow(dead_code, static_mut_refs)]
    fn request(len: usize) -> &'static [u8] {
        unsafe { &BUFFER[..len.min(BUFFER.len())] }
    }

    #[allow(dead_code, static_mut_refs)]
    fn give(bytes: Vec<u8>) -> usize {
        unsafe {
            BUFFER = bytes;
            BUFFER.len()
        }
    }

    #[cfg(feature = "pql")]
    #[no_mangle]
    pub extern "C" fn pql(len: usize) -> usize {
        let root = PqlQuery(Arc::new(Data::new()));
        give(serve_pql(&root, request(len)))
    }

    #[cfg(any(feature = "text", feature = "agql"))]
    #[no_mangle]
    pub extern "C" fn graphql(len: usize) -> usize {
        let Ok(text) = std::str::from_utf8(request(len)) else { return 0 };
        #[cfg(feature = "agql")]
        let json = serve_agql(&ag_schema(Arc::new(Data::new())), text);
        #[cfg(not(feature = "agql"))]
        let json = {
            let Ok(schema) = psio::graphql::schema_of::<PqlQuery>() else { return 0 };
            serve_text(&PqlQuery(Arc::new(Data::new())), &schema, text)
        };
        give(json.into_bytes())
    }
}
