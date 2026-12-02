//! One prepared query in a wasm module: the request is made from typed
//! values, the answer decoded into typed structs. No GraphQL text is parsed
//! here; the query was compiled when this crate was.
//!
//! The host calls `request(user, first)` for the bytes to send, and
//! `total(answer)` with what the service answered.

use psio::{PsszPack, PsszUnpack};

#[derive(Clone, Copy, Debug, Default, PartialEq, PsszPack, PsszUnpack)]
#[psio(transparent)]
pub struct AccountNumber {
    pub value: u64,
}

psio_pql_macros::pql_query! {
    mod holdings,
    schema = "../../tests/holdings-schema.bin",
    scalars(AccountNumber = crate::AccountNumber),
    query = r#"
        query($user: AccountNumber!, $first: Int = 25, $after: String) {
          holdings(user: $user, first: $first, after: $after) {
            edges { node { token { id precision } balance } cursor }
            pageInfo { hasNextPage endCursor }
          }
        }"#,
}

static mut BUFFER: Vec<u8> = Vec::new();

/// Room for `len` bytes the host writes (an answer).
#[no_mangle]
pub extern "C" fn buffer(len: usize) -> *mut u8 {
    // One thread, one buffer: a wasm module instance.
    #[allow(static_mut_refs)]
    unsafe {
        BUFFER = vec![0; len];
        BUFFER.as_mut_ptr()
    }
}

#[allow(static_mut_refs)]
fn give(bytes: Vec<u8>) -> usize {
    unsafe {
        BUFFER = bytes;
        BUFFER.len()
    }
}

/// Writes the request for a page of `user`'s holdings into the buffer
/// (`buffer(0)` is where) and returns its length; 0 when it cannot be made.
#[no_mangle]
pub extern "C" fn request(user: u64, first: i32) -> usize {
    #[cfg(not(feature = "runtime-compile"))]
    let body = holdings::Variables { user: AccountNumber { value: user }, first: (first >= 0).then_some(first), after: None }.request().ok();
    #[cfg(feature = "runtime-compile")]
    let body = runtime::request(user, first);
    give(body.unwrap_or_default())
}

/// Reads the answer in the buffer: the sum of the token ids of the page,
/// or -1 for a refusal, -2 for a service with other definitions, -3 for
/// bytes that are not an answer.
#[no_mangle]
pub extern "C" fn total(len: usize) -> i64 {
    #[allow(static_mut_refs)]
    let answer = unsafe { &BUFFER[..len.min(BUFFER.len())] };
    match holdings::read(answer) {
        Ok(holdings::Answer::Data { data, .. }) => data
            .and_then(|data| data.holdings)
            .map_or(0, |page| page.edges.iter().map(|edge| i64::from(edge.node.token.id)).sum()),
        Ok(holdings::Answer::Refused(_)) => -1,
        Ok(holdings::Answer::OtherDefinitions) => -2,
        Err(_) => -3,
    }
}

#[cfg(feature = "runtime-compile")]
mod runtime {
    use psio::graphql::{GqlSchema, Query, Variables};

    /// The same request, the query compiled from its text each time.
    pub fn request(user: u64, first: i32) -> Option<Vec<u8>> {
        let schema = GqlSchema::from_bytes(include_bytes!("../../../tests/holdings-schema.bin")).ok()?;
        let query = Query::prepare(&schema, super::holdings::TEXT, None, &Variables::new(), None).ok()?;
        let mut values = psio::graphql::prepared::Values::new(3);
        values.value(&user);
        values.option((first >= 0).then_some(first).as_ref());
        values.nothing();
        Some(psio::graphql::prepared::request(query.signature, &query.pql, &values.finish().ok()?))
    }
}
