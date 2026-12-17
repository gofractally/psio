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
//!
//! # Descriptions
//!
//! A schema documents itself: the doc comment of a derived type, of a field
//! and of a resolver method is its GraphQL description, an argument's is a
//! `#[graphql(desc = "..")]` on the parameter or a ``- `name`: text`` bullet
//! in the method's comment (the convention is spelled out on
//! [`graphql_object`](macro@crate::graphql_object)), a scalar's the `doc`
//! of its [`graphql_scalar!`](crate::graphql_scalar); `#[graphql(deprecated
//! = "why")]` and `specified_by` likewise. [`to_sdl`] writes them and
//! introspection answers them.
//!
//! They are **not** in the schema a query is compiled against: not in
//! [`GqlSchema::to_bytes`], not in a field's signature, so not in a prepared
//! query's. A schema read from bytes says nothing; a client that wants the
//! descriptions gives it the service's SDL text ([`GqlSchema::describe`]).
//! Two things follow for a service's authors: a doc comment on a resolver
//! is now public text (an implementation note belongs in a `//` comment),
//! and enum values and the members of an input record have no description,
//! because the model has enums and input records only as scalars.
//!
//! # Typed cursors
//!
//! [`Connection<T, C>`](Connection) pages by a cursor of any scalar type
//! `C`; `String` is the default and is, byte for byte, what a connection
//! was before the parameter ([`connection`] has the naming scheme).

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
    schema_of, schema_with_mutation, Arg, Field, FieldType, GqlSchema, ObjectType, Registry, ScalarDoc, UnionType,
};
pub use compile::{derive_response, request_error, run, variables_from_json, CompileError, Parameter, Query, Variables};
pub use connection::{Connection, Edge, PageInfo};
pub use introspection::{introspect, is_introspection};
pub use text::{to_graphql, to_sdl};
pub use service::{Client, Outcome, Post};
