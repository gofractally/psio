//! A service written for async-graphql, answered through `psio::graphql`.
//!
//! With these, an `impl` block or a struct can carry both sets of
//! attributes and its resolvers serve both a query sent as text
//! (async-graphql) and one sent as pql, unchanged:
//!
//! ```ignore
//! #[derive(SimpleObject, psio::GraphqlObject)]
//! struct Row { .. }
//!
//! #[psio::graphql_object]      // outermost: it reads the block as written
//! #[Object]
//! impl Query {
//!     async fn rows(&self, first: Option<i32>) -> async_graphql::Result<Connection<RawKey, Row>> { .. }
//! }
//! ```
//!
//! * `async fn`: the macro polls the future once (`exec::now`).
//! * `async_graphql::Result<T>`: a failed field, with the error's message.
//! * `async_graphql::connection::Connection<Cursor, Node>`: the connection
//!   type of this layer (`<Node>Connection`), cursors as their text.

use super::connection::Connection;
use super::exec::{Context, ErrorText, Output, Res};
use super::schema::{FieldType, Registry};
use crate::pssz::PsszResult;
use async_graphql::connection::{Connection as TextConnection, CursorType, EmptyFields};
use std::borrow::Cow;

impl ErrorText for async_graphql::Error {
    fn error_text(&self) -> String {
        self.message.clone()
    }
}

impl<C, N> Output for TextConnection<C, N, EmptyFields, EmptyFields>
where
    C: CursorType + Send + Sync,
    N: Output + async_graphql::OutputType,
{
    const FIXED: Option<usize> = None;
    const CAN_BE_EMPTY: bool = false;
    const KEY: u64 = <Connection<&N> as Output>::KEY;
    fn type_name() -> Cow<'static, str> {
        <Connection<&N> as Output>::type_name()
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        <Connection<&N> as Output>::field_type(registry)
    }
    fn scan(cx: &mut Context<'_>, has_set: bool, begin: u32, end: u32, depth: u32) -> Res<Option<u64>> {
        <Connection<&N> as Output>::scan(cx, has_set, begin, end, depth)
    }
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()> {
        Connection::new(
            self.edges.iter().map(|edge| (edge.cursor.encode_cursor(), &edge.node)),
            self.has_previous_page,
            self.has_next_page,
        )
        .emit(cx, out, begin, end)
    }
}
