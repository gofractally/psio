//! What a client needs to *use* a prepared query, and nothing else: no
//! parser, no compiler, no schema.
//!
//! A prepared query ([`Query::prepare`](super::Query::prepare), or
//! `pql_query!` at build time) is constant bytes and a signature. One call
//! of it is those, followed by the values of its parameters:
//!
//! ```ignore
//! let mut values = Values::new(2);          // one per parameter, in order
//! values.value(&user);                      // a value: the PSSZ of its type
//! values.option(first.as_ref());            // `None`: not given (the default)
//! let body = request(SIGNATURE, PQL, &values.finish()?);
//! let answer = send(&body);
//! match read::<Holdings>(&answer)? {        // the PSSZ of what the query selects
//!     Answer::Data { data, errors } => ..,
//!     Answer::Refused(why) => ..,
//!     Answer::OtherDefinitions => ..,       // the service changed: prepare again
//! }
//! ```
//!
//! The bytes are docs/pql.md's: `values` is a count, one 16-bit offset per
//! parameter, and the values written as an argument value in a query's heap
//! is (as they are when their type has a fixed size, else after a 16-bit
//! byte count).

use super::exec::{FieldError, MAX_VALUE_BYTES};
use crate::pssz::{Pssz, PsszPack, PsszUnpack};

/// The parameter values of one request.
pub struct Values {
    count: usize,
    next: usize,
    bytes: Vec<u8>,
    too_large: bool,
}

impl Values {
    /// For a query with `count` parameters; their values follow, in order.
    pub fn new(count: usize) -> Self {
        let mut bytes = vec![0u8; 2 + 2 * count];
        bytes[..2].copy_from_slice(&(count as u16).to_le_bytes());
        Self { count, next: 0, bytes, too_large: count > 255 }
    }

    fn slot(&mut self, value: u16) {
        if self.next < self.count {
            let at = 2 + 2 * self.next;
            self.bytes[at..at + 2].copy_from_slice(&value.to_le_bytes());
        } else {
            self.too_large = true;
        }
        self.next += 1;
    }

    fn here(&mut self) {
        match u16::try_from(self.bytes.len()) {
            Ok(at) => self.slot(at),
            Err(_) => self.too_large = true,
        }
    }

    /// The next parameter is not given: its default is used, or the
    /// argument is left out.
    pub fn nothing(&mut self) {
        self.slot(0);
    }

    /// The next parameter is null.
    pub fn null(&mut self) {
        self.slot(1);
    }

    /// The next parameter's value, already the PSSZ of its type, which has
    /// a fixed size.
    pub fn fixed(&mut self, pssz: &[u8]) {
        self.here();
        self.bytes.extend_from_slice(pssz);
    }

    /// The next parameter's value, already the PSSZ of its type, which has
    /// no fixed size.
    pub fn variable(&mut self, pssz: &[u8]) {
        self.here();
        match u16::try_from(pssz.len()) {
            Ok(count) => self.bytes.extend_from_slice(&count.to_le_bytes()),
            Err(_) => self.too_large = true,
        }
        self.bytes.extend_from_slice(pssz);
    }

    /// The next parameter's value.
    pub fn value<T: PsszPack<Pssz> + ?Sized>(&mut self, value: &T) {
        self.here();
        let at = self.bytes.len();
        if !T::IS_FIXED_SIZE {
            self.bytes.extend_from_slice(&[0, 0]);
        }
        if value.pssz_pack_checked(&mut self.bytes).is_err() {
            self.too_large = true;
        }
        if !T::IS_FIXED_SIZE {
            match u16::try_from(self.bytes.len() - at - 2) {
                Ok(count) => self.bytes[at..at + 2].copy_from_slice(&count.to_le_bytes()),
                Err(_) => self.too_large = true,
            }
        }
    }

    /// The next parameter's value, or (`None`) that it is not given.
    pub fn option<T: PsszPack<Pssz> + ?Sized>(&mut self, value: Option<&T>) {
        match value {
            Some(value) => self.value(value),
            None => self.nothing(),
        }
    }

    /// The bytes that follow the query in a request. An error when a value
    /// cannot be encoded or sent (the values of a request are at most 65535
    /// bytes, as a query's heap is), or when the values given are not one
    /// per parameter.
    pub fn finish(self) -> Result<Vec<u8>, &'static str> {
        if self.next != self.count {
            return Err("the values are not one per parameter");
        }
        if self.too_large || self.bytes.len() > MAX_VALUE_BYTES {
            return Err("the parameter values are larger than a request can carry");
        }
        // A query without parameters is followed by nothing.
        Ok(if self.count == 0 { Vec::new() } else { self.bytes })
    }
}

/// A request body: the signature, the query, and the values of its
/// parameters (empty for a query that has none).
pub fn request(signature: u64, pql: &[u8], values: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(8 + pql.len() + values.len());
    out.extend_from_slice(&signature.to_le_bytes());
    out.extend_from_slice(pql);
    out.extend_from_slice(values);
    out
}

/// What a service answered.
#[derive(Clone, Debug, PartialEq)]
pub enum Answer<T> {
    /// The query ran. `data` is `None` when a field that cannot be null
    /// failed with nothing nullable above it; a field that failed is null
    /// in `data` and has its reason in `errors` (the path is in unit
    /// indices: see [`FieldError`]).
    Data { data: Option<T>, errors: Vec<FieldError> },
    /// The request was refused, and nothing ran: why.
    Refused(String),
    /// The query was prepared for other definitions of the fields it uses
    /// than the service has now: prepare it again from the service's
    /// current schema.
    OtherDefinitions,
}

/// Reads a service's answer to a query whose selection `T` mirrors: the
/// data is the PSSZ of `T`, and is checked to be.
pub fn read<T: PsszPack<Pssz> + PsszUnpack<Pssz>>(answer: &[u8]) -> Result<Answer<T>, &'static str> {
    const MALFORMED: &str = "the answer is not a pql response";
    match answer.split_first() {
        Some((0, rest)) => {
            let (length, rest) = rest.split_first_chunk::<4>().ok_or(MALFORMED)?;
            let length = u32::from_le_bytes(*length) as usize;
            if length > rest.len() {
                return Err(MALFORMED);
            }
            let (data, errors) = rest.split_at(length);
            let errors = crate::pssz::decode_strict::<Pssz, Vec<FieldError>>(errors).map_err(|_| MALFORMED)?;
            let data = if data.is_empty() {
                None
            } else {
                Some(
                    crate::pssz::decode_strict::<Pssz, T>(data)
                        .map_err(|_| "the answer is not a value of the type the query selects")?,
                )
            };
            Ok(Answer::Data { data, errors })
        }
        Some((1, why)) => Ok(Answer::Refused(std::str::from_utf8(why).map_err(|_| MALFORMED)?.into())),
        Some((2, [])) => Ok(Answer::OtherDefinitions),
        _ => Err(MALFORMED),
    }
}

/// Where a field error is, in response keys: `page.edges[2].node`. `fields`
/// is the unit index and the response key of each field of the query (a
/// generated module's `FIELDS`).
pub fn path(fields: &[(u32, &str)], error: &FieldError) -> String {
    let mut out = String::new();
    for segment in &error.path {
        if segment & super::exec::INDEX != 0 {
            out.push_str(&format!("[{}]", segment & !super::exec::INDEX));
        } else {
            if !out.is_empty() {
                out.push('.');
            }
            out.push_str(fields.iter().find(|(unit, _)| unit == segment).map_or("?", |(_, key)| key));
        }
    }
    out
}
