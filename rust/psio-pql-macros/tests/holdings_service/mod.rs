//! A query service of the kind a client plugin asks: token holdings of an
//! account, by page. Shared by the test that keeps its published schema
//! file honest and the test that queries it through `pql_query!`.

use psio::graphql::Connection;
use psio::{GraphqlObject, PsszPack, PsszUnpack, ToPsszSchema};

/// An account: a number on the wire, a name as text.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PsszPack, PsszUnpack, ToPsszSchema)]
#[psio(transparent, custom = "AccountNumber")]
pub struct AccountNumber {
    pub value: u64,
}
psio::graphql_scalar!(AccountNumber);

#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Token {
    pub id: u32,
    pub precision: u8,
    pub symbol: Option<String>,
}

#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Holding {
    pub token: Token,
    pub balance: String,
    pub owner: AccountNumber,
}

pub struct Query;

/// The most holdings a page has, whatever a request asks.
pub const PAGE_CAP: i32 = 100;

#[psio::graphql_object]
impl Query {
    /// The holdings of `user`, `first` of them (25 unless said) after the
    /// cursor `after`.
    pub fn holdings(&self, user: AccountNumber, first: Option<i32>, after: Option<String>) -> Result<Connection<Holding>, String> {
        if user.value == 0 {
            return Err("no such account".into());
        }
        let start = after.and_then(|cursor| cursor.parse::<u32>().ok()).map_or(0, |n| n + 1);
        let count = first.unwrap_or(25).clamp(0, PAGE_CAP) as u32;
        let total = 240u32;
        let end = (start + count).min(total);
        Ok(Connection::new(
            (start..end).map(|i| {
                (
                    i.to_string(),
                    Holding {
                        token: Token { id: i, precision: (i % 9) as u8, symbol: (i % 2 == 0).then(|| format!("T{i}")) },
                        balance: format!("{}.{:04}", u64::from(i) * 1000 + user.value, i),
                        owner: user,
                    },
                )
            }),
            start > 0,
            end < total,
        ))
    }
}

/// The schema file a client compiles its queries against.
pub const SCHEMA_FILE: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/holdings-schema.bin");
