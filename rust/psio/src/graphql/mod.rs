//! GraphQL over reflected Rust types, in two halves that share a schema.
//!
//! * **A service** answers pql, a binary form of a GraphQL query, with the
//!   PSSZ value of what the query selects ([`execute`]). Its types say what
//!   they expose: `#[derive(GraphqlObject)]` for fields,
//!   `#[psio::graphql_object]` on an `impl` block for fields that take
//!   arguments or are computed. There is no query parser and no JSON in a
//!   service.
//! * **A client** turns query text into pql ([`compile`]) and the PSSZ
//!   response into JSON text ([`Response`]), using the service's
//!   [`GqlSchema`] — a PSSZ value a service can publish beside its code.
//!
//! Composed in one process they are a GraphQL engine: text in, JSON out
//! ([`run`]).
//!
//! This is the Rust counterpart of C++ `psio::graphql`, built around pql:
//! objects, unions, lists, optionals, tuples, maps and sets (`exec`: a tuple
//! of one type is a list, any other the object `Tuple_<A>_<B>`; a map is the
//! list of its entries), `ID` fields (`#[graphql(id)]`), field errors, arguments of any PSSZ
//! type (scalars, enums, input records, lists), mutations, the Relay
//! connection types, `__typename`, and introspection and SDL answered by
//! the client from the schema. Not here: interfaces, subscriptions, and a
//! per-field cost model (a service bounds a query by its size, its depth
//! and the size of its response).

pub mod codegen;
pub mod compile;
pub mod connection;
pub mod exec;
#[cfg(feature = "async-graphql")]
pub mod interop;
pub mod introspection;
pub mod parser;
pub mod prepared;
pub mod schema;
pub mod service;
pub mod text;

pub use exec::{
    execute, execute_mutation, execute_with, respond, respond_checked, respond_with_mutation, Args, Context, FieldError, FieldScan,
    FieldCost, Fields, Input, PageArg, Invalid, Limits, Methods, Object, Output, RecordState, Res, Union, ViewFields, ViewOutput,
};
pub use schema::{
    schema_of, schema_with_mutation, Arg, Field, FieldType, GqlSchema, ObjectType, Registry, UnionType,
};
pub use compile::{derive_response, request_error, run, variables_from_json, CompileError, Parameter, Query, Variables};
pub use connection::{Connection, Edge, PageInfo};
pub use introspection::{introspect, is_introspection};
pub use text::{to_graphql, to_sdl};
pub use service::{Client, Outcome, Post};
