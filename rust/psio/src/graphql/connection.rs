//! The Relay cursor-connection shape: `edges { node cursor }`, the `nodes`
//! shortcut, and `pageInfo`.
//!
//! These are plain values: whatever pages the rows (a table index, an event
//! log) builds one. `Connection<Balance>` is the GraphQL type
//! `BalanceConnection`, its edges `BalanceEdge`.
//!
//! # The cursor's type
//!
//! A cursor is `String` unless the connection says otherwise:
//! `Connection<T, C>`, `Edge<T, C>` and `PageInfo<C>` take any `C` that is a
//! GraphQL scalar (an integer, a fixed byte array, a type declared with
//! [`graphql_scalar!`](crate::graphql_scalar)). With compiled queries and
//! packed answers a cursor need not be text: it can be the key of the row,
//! eight bytes where it was an encoded string, and one a client can compute.
//! The field's `before` / `after` arguments are then of the same type
//! (`after: Option<u64>`), so a query with a malformed cursor does not
//! compile.
//!
//! The GraphQL names say which cursor a connection has, since two
//! connections of one node type with different cursors are different types:
//!
//! | Rust | connection | edge | page info |
//! |---|---|---|---|
//! | `Connection<Balance>` (`String`) | `BalanceConnection` | `BalanceEdge` | `PageInfo` |
//! | `Connection<Transfer, u64>` | `TransferConnectionByUInt64` | `TransferEdgeByUInt64` | `PageInfoByUInt64` |
//!
//! The rule: `By` and the cursor's scalar name (as a composed name has it:
//! [`Output::compose_name`]) after the name the type has with a `String`
//! cursor; nothing for `String` (and `str`), so that a schema with text
//! cursors, the queries prepared against it and their signatures are what
//! they were before the cursor was a parameter.

use super::exec::{is_text_key, Output};
use crate::{graphql_object, GraphqlObject};

/// What a cursor of type `C` adds to the names of a connection's types:
/// nothing for `String`, else `By<the scalar's name>`.
pub fn cursor_suffix<C: Output>() -> String {
    if is_text_key(C::KEY) {
        String::new()
    } else {
        format!("By{}", C::compose_name())
    }
}

// (No doc comments on the fields and the method below: a doc comment is a
// description, and these types are in every schema that pages. Their SDL is
// what the other implementations write for them.)

#[derive(Clone, Debug, Default, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate", cursor = "C")]
pub struct PageInfo<C = String> {
    pub has_previous_page: bool,
    pub has_next_page: bool,
    #[graphql(signature_as = "Option<String>")]
    pub start_cursor: Option<C>,
    #[graphql(signature_as = "Option<String>")]
    pub end_cursor: Option<C>,
}

#[derive(Clone, Debug, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate", cursor = "C")]
pub struct Edge<T, C = String> {
    pub node: T,
    #[graphql(signature_as = "String")]
    pub cursor: C,
}

#[derive(Clone, Debug, PartialEq, Eq, GraphqlObject)]
#[graphql(crate = "crate", complex, cursor = "C")]
pub struct Connection<T, C = String> {
    #[graphql(signature_as = "Vec<Edge<T>>")]
    pub edges: Vec<Edge<T, C>>,
    #[graphql(signature_as = "PageInfo")]
    pub page_info: PageInfo<C>,
}

#[graphql_object(crate = "crate", complex)]
impl<T, C> Connection<T, C> {
    // The nodes of the edges, without their cursors.
    fn nodes(&self) -> Vec<&T> {
        self.edges.iter().map(|edge| &edge.node).collect()
    }
}

impl<T, C: Clone> Connection<T, C> {
    /// A page from its rows and their cursors, in order.
    pub fn new(rows: impl IntoIterator<Item = (C, T)>, has_previous_page: bool, has_next_page: bool) -> Self {
        let edges: Vec<Edge<T, C>> = rows.into_iter().map(|(cursor, node)| Edge { node, cursor }).collect();
        let page_info = PageInfo {
            has_previous_page,
            has_next_page,
            start_cursor: edges.first().map(|edge| edge.cursor.clone()),
            end_cursor: edges.last().map(|edge| edge.cursor.clone()),
        };
        Self { edges, page_info }
    }
}
