//! What a service does with a request body, and what a client does with the
//! answer, when the two share nothing but bytes.
//!
//! A query names fields by slot, so it is only meaningful against the field
//! definitions it was compiled for. A request therefore starts with the
//! query's signature (`exec::fold`): a hash of the definitions of the fields
//! the query uses, as the client's copy of the schema has them. The service
//! computes the same hash from its own code while it checks the query, and
//! when the two differ it says so instead of answering; the client fetches
//! the schema again and compiles again. A change to a field no query of the
//! client uses disturbs nothing.
//!
//! ```text
//! request   signature: u64, then the pql query, then (for a prepared query)
//!           the values of its parameters
//! answer    0, data length: u32, data (PSSZ), the PSSZ of the field errors
//!           1, the reason the query was refused (UTF-8)
//!           2  the query was compiled for other field definitions
//! ```

use super::compile::{request_error, Query, Variables};
use super::exec::{respond_checked, Limits, Object};
use super::schema::{schema_of, GqlSchema};
use crate::pssz::dynamic::json::CustomHandlers;
use crate::pssz::PsszResult;

/// The answer byte for "compiled for other field definitions".
pub const OTHER_SCHEMA: u8 = 2;

/// The hash of a schema's bytes: how a client tells whether the schema a
/// service publishes is the one it already has.
pub fn schema_hash(schema_bytes: &[u8]) -> u32 {
    // FNV-1a, 64 bits, folded: an identity check, not a digest.
    let mut hash = 0xcbf2_9ce4_8422_2325u64;
    for byte in schema_bytes {
        hash = (hash ^ u64::from(*byte)).wrapping_mul(0x0000_0100_0000_01b3);
    }
    (hash ^ (hash >> 32)) as u32
}

/// The schema of the service whose query root is `Q`, as the bytes it
/// publishes, and their hash.
pub fn published_schema<Q: Object>() -> PsszResult<(Vec<u8>, u32)> {
    let bytes = schema_of::<Q>()?.to_bytes()?;
    let hash = schema_hash(&bytes);
    Ok((bytes, hash))
}

/// The request body for a compiled query. (For one with parameters,
/// [`Query::request`] adds their values.)
pub fn request(query: &Query) -> Vec<u8> {
    let mut out = Vec::with_capacity(8 + query.pql.len());
    out.extend_from_slice(&query.signature.to_le_bytes());
    out.extend_from_slice(&query.pql);
    out
}

/// Answers one request body. Nothing about the schema is built here: the
/// query's signature is checked against the service's own field definitions
/// as the query is scanned.
pub fn answer<Q: Object>(root: &Q, body: &[u8], limits: &Limits) -> Vec<u8> {
    match body.split_first_chunk::<8>() {
        Some((signature, pql)) => respond_checked(root, pql, u64::from_le_bytes(*signature), limits),
        None => {
            let mut out = vec![1u8];
            out.extend_from_slice(b"not a pql request");
            out
        }
    }
}

/// [`answer`] for a service with a mutation root: the request says which
/// of the two it is for.
pub fn answer_with_mutation<Q: Object, M: Object>(query: &Q, mutation: &M, body: &[u8], limits: &Limits) -> Vec<u8> {
    match body.split_first_chunk::<8>() {
        Some((signature, pql)) => super::exec::respond_checked_with_mutation(
            query,
            mutation,
            pql,
            u64::from_le_bytes(*signature),
            limits,
        ),
        None => {
            let mut out = vec![1u8];
            out.extend_from_slice(b"not a pql request");
            out
        }
    }
}

/// A client's copy of a service's schema.
pub struct Published {
    pub schema: GqlSchema,
    pub hash: u32,
}

impl Published {
    pub fn from_bytes(bytes: &[u8]) -> PsszResult<Self> {
        Ok(Self { schema: GqlSchema::from_bytes(bytes)?, hash: schema_hash(bytes) })
    }
}

/// What a [`Client`] asks its transport to send.
pub enum Post<'a> {
    /// Fetch the service's published schema bytes.
    Schema,
    /// Send this request body and return the answer bytes.
    Query(&'a [u8]),
}

/// GraphQL text in, GraphQL JSON out, over a transport that carries bytes.
///
/// It keeps the service's schema once it has it, compiles each query against
/// it, and reads the answer. When the service says the query was compiled
/// for other field definitions (it was upgraded), the schema is fetched
/// again and the query compiled again, once.
#[derive(Default)]
pub struct Client {
    published: Option<Published>,
    plain: bool,
}

/// What [`Client::try_graphql`] has for a query.
pub enum Outcome {
    /// The GraphQL response.
    Answer(String),
    /// The query does not compile against the service's schema: the reason.
    /// Nothing was sent.
    NotCompiled(String),
}

impl Client {
    pub fn new() -> Self {
        Self::default()
    }

    /// A client that writes every 64-bit integer as a JSON number, as
    /// async-graphql does (`Query::plain_reader`).
    pub fn plain_json() -> Self {
        Self { published: None, plain: true }
    }

    /// The schema in use, if one was fetched.
    pub fn schema(&self) -> Option<&GqlSchema> {
        self.published.as_ref().map(|p| &p.schema)
    }

    /// Runs `text`. `Ok` is always a GraphQL response: `{"data":...}`,
    /// with `"errors"` when fields failed, or `{"errors":[...]}` when the
    /// query does not compile or the service refused it. `Err` is a failure
    /// of the transport or an answer that cannot be read.
    pub fn graphql<E: From<String>>(
        &mut self,
        text: &str,
        variables: &Variables,
        handlers: Option<&CustomHandlers>,
        post: impl FnMut(Post<'_>) -> Result<Vec<u8>, E>,
    ) -> Result<String, E> {
        Ok(match self.try_graphql(text, variables, handlers, post)? {
            Outcome::Answer(json) => json,
            Outcome::NotCompiled(why) => request_error(&why),
        })
    }

    /// [`Client::graphql`], telling a query that does not compile apart from
    /// one that was answered: a caller with another way to send the text can
    /// then use it.
    pub fn try_graphql<E: From<String>>(
        &mut self,
        text: &str,
        variables: &Variables,
        handlers: Option<&CustomHandlers>,
        mut post: impl FnMut(Post<'_>) -> Result<Vec<u8>, E>,
    ) -> Result<Outcome, E> {
        for attempt in 0..2 {
            if self.published.is_none() {
                let bytes = post(Post::Schema)?;
                let published = Published::from_bytes(&bytes)
                    .map_err(|e| E::from(format!("the service's schema cannot be read: {e}")))?;
                self.published = Some(published);
            }
            let published = self.published.as_ref().expect("fetched above");
            // A question about the schema is answered from the schema: the
            // service has nothing that could.
            if super::introspection::is_introspection(text) {
                return Ok(Outcome::Answer(super::introspection::introspect(&published.schema, text, variables)));
            }
            let query = match Query::new(&published.schema, text, None, variables, handlers) {
                Ok(query) => query,
                // A query that does not compile against a stale schema may
                // compile against the current one: ask before refusing it.
                Err(error) if attempt == 0 && !self.is_current(&mut post)? => {
                    let _ = error;
                    continue;
                }
                Err(error) => return Ok(Outcome::NotCompiled(error.to_string())),
            };
            let answer = post(Post::Query(&request(&query)))?;
            if answer == [OTHER_SCHEMA] {
                // The service was upgraded since the schema was fetched: get
                // the new one and compile again. If it publishes the schema
                // already held, compiling again would change nothing.
                if attempt == 0 && !self.is_current(&mut post)? {
                    continue;
                }
                return Ok(Outcome::Answer(request_error(
                    "the service refused the query as compiled for other field definitions than the ones it publishes",
                )));
            }
            return query
                .response_json_as(&published.schema, handlers, &answer, self.plain)
                .map(Outcome::Answer)
                .map_err(E::from);
        }
        Err(E::from(String::from("the service's schema changed while the query was being sent")))
    }

    /// Whether the schema held is the one the service publishes now. When it
    /// is not, the new one replaces it.
    fn is_current<E: From<String>>(
        &mut self,
        post: &mut impl FnMut(Post<'_>) -> Result<Vec<u8>, E>,
    ) -> Result<bool, E> {
        let bytes = post(Post::Schema)?;
        let fresh = Published::from_bytes(&bytes)
            .map_err(|e| E::from(format!("the service's schema cannot be read: {e}")))?;
        let current = self.published.as_ref().is_some_and(|held| held.hash == fresh.hash);
        self.published = Some(fresh);
        Ok(current)
    }
}
