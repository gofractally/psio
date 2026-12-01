//! The Relay cursor-connection shape: `edges { node cursor }`, the `nodes`
//! shortcut, and `pageInfo`.
//!
//! These are plain values: whatever pages the rows (a table index, an event
//! log) builds one. `Connection<Balance>` is the GraphQL type
//! `BalanceConnection`, its edges `BalanceEdge`.

use crate::{graphql_object, GraphqlObject};

#[derive(Clone, Debug, Default, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate")]
pub struct PageInfo {
    pub has_previous_page: bool,
    pub has_next_page: bool,
    pub start_cursor: Option<String>,
    pub end_cursor: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate")]
pub struct Edge<T> {
    pub node: T,
    pub cursor: String,
}

#[derive(Clone, Debug, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate", complex)]
pub struct Connection<T> {
    pub edges: Vec<Edge<T>>,
    pub page_info: PageInfo,
}

#[graphql_object(crate = "crate", complex)]
impl<T> Connection<T> {
    /// The nodes of the edges, without their cursors.
    fn nodes(&self) -> Vec<&T> {
        self.edges.iter().map(|edge| &edge.node).collect()
    }
}

impl<T> Connection<T> {
    /// A page from its rows and their cursors, in order.
    pub fn new(rows: impl IntoIterator<Item = (String, T)>, has_previous_page: bool, has_next_page: bool) -> Self {
        let edges: Vec<Edge<T>> = rows.into_iter().map(|(cursor, node)| Edge { node, cursor }).collect();
        let page_info = PageInfo {
            has_previous_page,
            has_next_page,
            start_cursor: edges.first().map(|edge| edge.cursor.clone()),
            end_cursor: edges.last().map(|edge| edge.cursor.clone()),
        };
        Self { edges, page_info }
    }
}
