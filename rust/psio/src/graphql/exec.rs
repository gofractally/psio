//! The service side: a pql query run against Rust values, the PSSZ response
//! written directly.
//!
//! ```ignore
//! let mut out = Vec::new();
//! let errors = psio::graphql::execute(&root, pql_bytes, &mut out)?;
//! ```
//!
//! No query text, no names, no JSON. Two passes over the query's units:
//!
//! * **scan** checks every unit (the slot exists and is visible, a selection
//!   set exactly where the field is an object, arguments well formed) and
//!   computes each selection set's PSSZ width and fixed-region size
//!   (docs/pssz-spec.md 3.2, `fit`);
//! * **emit** calls the handlers and appends bytes.
//!
//! The response is the PSSZ value of the type the query selects: each
//! selection set an extensible record whose members are the selected fields
//! in query order, an `Option` / `Result` an optional, a `Vec` a list. A leaf
//! is written by its own `PsszPack`, so every PSIO type can be a leaf. The
//! bytes are canonical: the schema-driven encoder, given the same value and
//! the type [`derive_response`](super::compile::derive_response) builds,
//! writes the same bytes.
//!
//! The handlers come from `#[derive(GraphqlObject)]` and
//! `#[psio::graphql_object]` (psio-macros): per object type, a `match` on the
//! slot.
//!
//! ## pql (little-endian 16-bit units)
//!
//! ```text
//! header 8 bytes: 'p' 1 op P, unit count: u16, heap bytes: u16
//!                 (op 0: query, 1: mutation; P: how many parameters)
//! field unit      slot: 12 bits | SET 0x1000 | ARGS 0x2000
//!                 slot 0xFFF: `__typename`
//!   if SET        + 1 unit: the units of the selection set below
//!   if ARGS       + 1 unit per argument: last:1 param:5 src:2 small:8
//!                   src 0: the value is `small` (an integer 0..=255)
//!                   src 1: + 1 unit, the heap offset of the value
//!                   src 2: null
//!                   src 3: the value of parameter `small`
//! under a union  per member type selected: ON 0x4000 | member index, then
//!                 1 unit (the units of that member's selection set), then
//!                 the set; ascending member index
//! parameters      after the units, when P > 0: 2 units per parameter,
//!                 flags (1: declared non-null, 2: has a default) and the
//!                 heap offset of the default (0 without one)
//! heap            an argument value is the PSSZ of its type: as is when the
//!                 type has a fixed size, else after a u16 byte count
//! values          after the heap, in a request for a query with parameters:
//!                 count: u16 (= P), one u16 per parameter, the values.
//!                 0: no value is given, 1: null, else the offset from the
//!                 start of `values` of the value, written as in the heap
//! ```
//!
//! A query without parameters (P = 0) is what it was before there were any:
//! docs/pql.md has the whole of it.

use super::schema::{Arg, Field, FieldType, Registry};
pub use crate::pssz::PsszError;
use crate::pssz::{Pssz, PsszPack, PsszResult, PsszUnpack};
use crate::pssz_schema_ir::{AnyType, ToPsszSchema};
use crate::pssz_view::PsszView;
use std::borrow::Cow;

pub const SET: u16 = 0x1000;
pub const ARGS: u16 = 0x2000;
/// A type condition under a union: `ON | member index`.
pub const ON: u16 = 0x4000;
/// The slot of `__typename`.
pub const TYPENAME: u16 = 0x0FFF;
/// A list index in an error path (`INDEX | i`); otherwise the unit index of a field.
pub const INDEX: u32 = 0x8000_0000;
pub const MAX_DEPTH: u32 = 32;
/// The source of an argument whose value is a parameter's.
pub const PARAMETER: u16 = 3;
/// In a parameter's flags: it was declared non-null (`$id: Int!`).
pub const PARAM_REQUIRED: u16 = 1;
/// In a parameter's flags: it has a default, in the heap.
pub const PARAM_DEFAULT: u16 = 2;
/// The most bytes the parameter values of a request may take: they are
/// addressed by 16-bit offsets, as the heap is.
pub const MAX_VALUE_BYTES: usize = 0xFFFF;

/// Where a query's signature starts.
pub const SIGNATURE_START: u64 = 0xcbf2_9ce4_8422_2325;
/// What `__typename` folds in.
pub const TYPENAME_SIGNATURE: u64 = 0x5f5f_7479_7065_6e61;
/// What a type condition on member `index` of a union folds in.
pub const fn member_signature(index: usize) -> u64 {
    0x6f6e_0000_0000_0000 | index as u64
}

/// A query's signature: a hash of the fields it visits, as the two sides
/// define them. A query names fields by slot, so it means what its author
/// intended only if the service still has, in each slot the query uses, the
/// field the client's schema says is there — the same name, type and
/// arguments. Each field has a signature, a constant of the service's code
/// that its schema publishes; a client folds those of the fields its query
/// uses, the service folds its own while it scans the query, and a query
/// whose two folds differ is not run. Nothing is built or hashed per request
/// beyond this: one multiplication per field.
///
/// A field's signature is the hash of its name, the text of its type and of
/// its arguments' names and types, and the wire facts of the leaf types
/// involved (fixed size, minimum and maximum encoded size). It does not see
/// through a type alias whose definition changes while its size stays.
#[inline]
pub const fn fold(state: u64, signature: u64) -> u64 {
    (state ^ signature).wrapping_mul(0x0000_0100_0000_01b3).rotate_left(23)
}

/// The wire facts of a leaf type, for a field's signature.
pub const fn wire_signature<T: PsszPack<Pssz> + ?Sized>() -> u64 {
    let max = match T::MAX_ENCODED_SIZE {
        Some(n) => n as u64,
        None => u64::MAX,
    };
    let fixed = if T::IS_FIXED_SIZE { T::FIXED_SIZE as u64 + 1 } else { 0 };
    fold(fold(fold(0x77, fixed), T::MIN_ENCODED_SIZE as u64), max)
}

/// The key of a type named `text` (its path): see [`Output::KEY`].
pub const fn type_key(text: &str) -> u64 {
    let bytes = text.as_bytes();
    let mut hash = SIGNATURE_START;
    let mut i = 0;
    while i < bytes.len() {
        hash = (hash ^ bytes[i] as u64).wrapping_mul(0x0000_0100_0000_01b3);
        i += 1;
    }
    if hash == 0 {
        1
    } else {
        hash
    }
}

/// The key of a type made from another (`Option<T>`, a tuple's next
/// element): unknown when either is.
pub const fn join_key(key: u64, with: u64) -> u64 {
    if key == 0 || with == 0 {
        return 0;
    }
    match fold(key, with) {
        0 => 1,
        joined => joined,
    }
}

/// [`join_key`] over several keys, in order.
pub const fn join_keys(keys: &[u64]) -> u64 {
    let mut key = keys[0];
    let mut i = 1;
    while i < keys.len() {
        key = join_key(key, keys[i]);
        i += 1;
    }
    key
}

/// Why a query was refused. The response is not written.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Invalid(pub &'static str);

pub type Res<T> = Result<T, Invalid>;

/// What a service allows one query.
#[derive(Clone, Copy, Debug)]
pub struct Limits {
    /// The response stops being written, and the query fails, past this size.
    pub max_response_bytes: usize,
    /// The most field and argument units a query may have.
    pub max_units: usize,
    /// Off unless set: the most a query may cost, estimated before anything
    /// runs. A field costs 1 (or its `cost`), plus what is selected beneath
    /// it, times its page size when it is a list: the value of its `first` /
    /// `last` argument, else `default_list_size`. A page size given to a
    /// field that is not a list (a connection) is the size of the first list
    /// beneath it.
    ///
    /// A host that already bounds what a query may do (a wasm execution
    /// limit, a timeout) has no need of it; a service that runs unbounded
    /// may want it.
    pub max_complexity: Option<u64>,
    /// The page size assumed for a list with no `first` / `last`, when
    /// `max_complexity` is set.
    pub default_list_size: u32,
}

impl Default for Limits {
    fn default() -> Self {
        Self { max_response_bytes: 8 << 20, max_units: 8192, max_complexity: None, default_list_size: 10 }
    }
}

/// A field that failed: it is null in the response.
#[derive(Clone, Debug, PartialEq, crate::PsszPack, crate::PsszUnpack)]
#[psio(crate = "crate")]
pub struct FieldError {
    pub message: String,
    /// From the root: the unit index of each field, `INDEX | i` for element
    /// `i` of a list.
    pub path: Vec<u32>,
}

#[derive(Clone, Copy, Default)]
struct SetInfo {
    width: u8,
    fixed: u32,
    /// The set selects every field of a stored record, in order: the
    /// record's bytes are the response's.
    identity: bool,
}

/// One query being run.
pub struct Context<'q> {
    units: &'q [u8],
    n_units: u32,
    /// The heap, then (for a query with parameters) the request's values.
    heap: &'q [u8],
    n_heap: usize,
    /// The parameter table: 4 bytes per parameter.
    params: &'q [u8],
    /// 0: query, 1: mutation.
    pub operation: u8,
    limits: Limits,
    info: Vec<SetInfo>,   // by the unit index of a set's first unit
    slots: Vec<u32>,      // offset-slot positions of the records being written
    path: Vec<u32>,
    signature: u64,
    /// Whether the optional just written was written as absent.
    absent: bool,
    /// Scan: whether what was just scanned selects all of a stored value.
    identity: bool,
    /// Scan: the cost of what was scanned so far at this level, and the page
    /// size a field above gave for the next list.
    cost: u64,
    page: Option<u32>,
    /// Scan: why the first argument that is not a value of its type is not
    /// one. The request is refused for it once the scan is done (a query for
    /// other field definitions is that first), and before any field is run.
    bad_argument: Option<Invalid>,
    /// Field errors, in response order.
    pub errors: Vec<FieldError>,
}

impl<'q> Context<'q> {
    pub fn open(pql: &'q [u8], limits: &Limits) -> Res<Self> {
        if pql.len() < 8 || pql[0] != b'p' || pql[1] != 1 || pql[2] > 1 {
            return Err(Invalid("not a pql query"));
        }
        let n_params = usize::from(pql[3]);
        let n_units = u32::from(u16::from_le_bytes([pql[4], pql[5]]));
        let n_heap = usize::from(u16::from_le_bytes([pql[6], pql[7]]));
        let units_end = 8 + 2 * n_units as usize;
        let heap_at = units_end + 4 * n_params;
        let query_end = heap_at + n_heap;
        // Without parameters nothing follows the heap; with them, the
        // request's values do.
        if if n_params == 0 { pql.len() != query_end } else { pql.len() < query_end } {
            return Err(Invalid("the size does not match the header"));
        }
        if n_units as usize > limits.max_units {
            return Err(Invalid("the query is larger than this service allows"));
        }
        let params = &pql[units_end..heap_at];
        if n_params != 0 {
            let values = &pql[query_end..];
            if values.len() < 2 + 2 * n_params {
                return Err(Invalid("the parameter values are cut short"));
            }
            if values.len() > MAX_VALUE_BYTES {
                return Err(Invalid("the parameter values are larger than a request can carry"));
            }
            if usize::from(u16::from_le_bytes([values[0], values[1]])) != n_params {
                return Err(Invalid("the request does not give one value per parameter"));
            }
            for entry in params.chunks_exact(4) {
                let flags = u16::from_le_bytes([entry[0], entry[1]]);
                let default = usize::from(u16::from_le_bytes([entry[2], entry[3]]));
                let has_default = flags & PARAM_DEFAULT != 0;
                if flags & !(PARAM_REQUIRED | PARAM_DEFAULT) != 0 || (!has_default && default != 0) || default > n_heap {
                    return Err(Invalid("a parameter the service cannot read"));
                }
            }
        }
        Ok(Self {
            units: &pql[8..units_end],
            n_units,
            heap: &pql[heap_at..],
            n_heap,
            params,
            operation: pql[2],
            limits: *limits,
            info: vec![SetInfo::default(); n_units as usize],
            slots: Vec::new(),
            path: Vec::new(),
            signature: SIGNATURE_START,
            absent: false,
            identity: false,
            cost: 0,
            page: None,
            bad_argument: None,
            errors: Vec::new(),
        })
    }
    #[inline]
    pub fn unit(&self, i: u32) -> u16 {
        let at = 2 * i as usize;
        u16::from_le_bytes([self.units[at], self.units[at + 1]])
    }
    pub fn unit_count(&self) -> u32 {
        self.n_units
    }
    /// Folds one visited thing into the query's signature.
    #[inline]
    pub fn fold(&mut self, signature: u64) {
        self.signature = fold(self.signature, signature);
    }
    /// The signature of what the scan visited: see [`fold`].
    pub fn signature(&self) -> u64 {
        self.signature
    }
    /// A field failed where no null can go: the error is recorded and the
    /// failure rises ([`RISING`]) to the nearest nullable position, which
    /// becomes null. This is GraphQL's rule, and what the C++ library does.
    pub fn rise<T>(&mut self, message: String) -> Res<T> {
        self.field_error(message);
        Err(RISING)
    }
    /// Records a field error at the field being written.
    pub fn field_error(&mut self, message: String) {
        self.errors.push(FieldError { message, path: self.path.clone() });
    }

    /// `len` bytes of an argument value at `at`: inside the heap, or inside
    /// the request's parameter values, and never across the two.
    #[inline]
    pub fn value_bytes(&self, at: usize, len: usize) -> Option<&'q [u8]> {
        let end = at.checked_add(len)?;
        if end <= self.n_heap || at >= self.n_heap + 2 {
            self.heap.get(at..end)
        } else {
            None
        }
    }

    /// What the request gives parameter `index` (which the scan found to be
    /// one of the query's): where its value is, null, or nothing.
    #[inline]
    fn parameter(&self, index: u8) -> Res<Given> {
        let entry = 4 * usize::from(index);
        let unit = |bytes: &[u8], at: usize| u16::from_le_bytes([bytes[at], bytes[at + 1]]);
        let flags = unit(self.params, entry);
        let values = &self.heap[self.n_heap..];
        match usize::from(unit(values, 2 + 2 * usize::from(index))) {
            0 if flags & PARAM_DEFAULT != 0 => Ok(Given::At(u32::from(unit(self.params, entry + 2)))),
            0 if flags & PARAM_REQUIRED != 0 => Err(Invalid("a required parameter has no value")),
            0 => Ok(Given::Nothing),
            1 if flags & PARAM_REQUIRED != 0 => Err(Invalid("null for a parameter that is not nullable")),
            1 => Ok(Given::Null),
            at if at < 2 + self.params.len() / 2 || at > values.len() => {
                Err(Invalid("a parameter value outside the request's values"))
            }
            at => Ok(Given::At((self.n_heap + at) as u32)),
        }
    }

    /// The page size a field's arguments give: the value of `first`, else
    /// of `last` (the units at `at` were checked by `skip_args`), each read
    /// at the width its argument is declared with. A page size that is a
    /// parameter is the one this request gives.
    fn page_size(&self, mut at: u32, cost: FieldCost) -> Option<u32> {
        let (mut first, mut last) = (None, None);
        // An integer of the argument's width; a negative one is no page,
        // one past 32 bits is the largest page there is.
        let page = |from: usize, arg: PageArg| {
            let bytes = self.value_bytes(from, usize::from(arg.bytes))?;
            let mut raw = [0u8; 8];
            raw[..bytes.len()].copy_from_slice(bytes);
            let value = u64::from_le_bytes(raw);
            if arg.signed && bytes.last().is_some_and(|top| top & 0x80 != 0) {
                return Some(0);
            }
            Some(u32::try_from(value).unwrap_or(u32::MAX))
        };
        loop {
            let a = self.unit(at);
            at += 1;
            let (param, src) = (((a >> 10) & 31) as i8, (a >> 8) & 3);
            let arg = if param == cost.first.index { Some(cost.first) } else if param == cost.last.index { Some(cost.last) } else { None };
            let from = match src {
                1 => {
                    at += 1;
                    Some(usize::from(self.unit(at - 1)))
                }
                PARAMETER => match self.parameter(a as u8) {
                    Ok(Given::At(from)) => Some(from as usize),
                    _ => None,
                },
                _ => None,
            };
            if let Some(arg) = arg {
                let value = match (src, from) {
                    (0, _) => Some(u32::from(a as u8)),
                    (_, Some(from)) => page(from, arg),
                    _ => None,
                };
                if param == cost.first.index {
                    first = value;
                } else {
                    last = value;
                }
            }
            if a & 0x8000 != 0 {
                return first.or(last);
            }
        }
    }

    fn skip_args(&self, at: &mut u32, end: u32, params: usize) -> Res<()> {
        // The index after the last argument given: they ascend, each once.
        let mut next = 0;
        loop {
            if *at >= end {
                return Err(Invalid("arguments run past the selection set"));
            }
            let a = self.unit(*at);
            *at += 1;
            let src = (a >> 8) & 3;
            let index = usize::from((a >> 10) & 31);
            if index >= params {
                return Err(Invalid("no such argument"));
            }
            if index < next {
                return Err(ARGUMENT_ORDER);
            }
            next = index + 1;
            if src == PARAMETER && 4 * usize::from(a as u8) >= self.params.len() {
                // Also what a query without parameters gets for this source.
                return Err(Invalid(if self.params.is_empty() { "no such argument" } else { "no such parameter" }));
            }
            if src == 1 {
                if *at >= end || usize::from(self.unit(*at)) > self.n_heap {
                    return Err(Invalid("an argument value outside the heap"));
                }
                *at += 1;
            }
            if a & 0x8000 != 0 {
                return Ok(());
            }
        }
    }
}

/// Whether `key` is that of `String` or `str`: a connection whose cursor is
/// text has the names and the key it had before cursors were typed
/// (`connection`).
pub const fn is_text_key(key: u64) -> bool {
    key == <String as Output>::KEY || key == <str as Output>::KEY
}

/// What a request gives a parameter.
enum Given {
    /// A value, at this offset of the heap and the values after it.
    At(u32),
    Null,
    Nothing,
}

// ── Output ──────────────────────────────────────────────────────────────────

/// A type a field can hold.
pub trait Output {
    /// Its size inline in a record's fixed region; `None`: an offset slot.
    const FIXED: Option<usize>;
    /// Whether its encoding can be zero bytes (then an optional of it has a
    /// selector byte; docs/pssz-spec.md 3.4).
    const CAN_BE_EMPTY: bool;
    /// An optional: absent as a trailing record field, it is not written.
    const NULLABLE: bool = false;
    /// The wire facts a field of this type adds to its signature
    /// ([`wire_signature`] for a leaf; an object's fields have their own).
    const WIRE: u64 = 0;
    /// A list (through optionals and references): a page size multiplies
    /// the cost of what is selected on it.
    const IS_LIST: bool = false;
    /// Tells this Rust type from another, where only that is asked: a tuple
    /// whose elements all have one key is a list of them, any other tuple an
    /// object (what C++ does with a `std::tuple` of one type). 0: not known,
    /// and equal to nothing; the derives and the library's own types set it.
    const KEY: u64 = 0;
    fn is_absent(&self) -> bool {
        false
    }
    /// The GraphQL name of the type (of the named type inside an optional or a list).
    fn type_name() -> Cow<'static, str>;
    /// The type inside a composed name (`Tuple_Int_OptionalString_TagList`).
    fn compose_name() -> String {
        Self::type_name().into_owned()
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType>;
    /// Checks the selection `[begin, end)` under a field of this type and
    /// returns the type's inferred bound (`None`: unbounded).
    fn scan(cx: &mut Context<'_>, has_set: bool, begin: u32, end: u32, depth: u32) -> Res<Option<u64>>;
    /// Appends the encoding of `self` under the selection `[begin, end)`.
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()>;
}

/// Fields by slot: an object type's own, or those another type flattens in.
pub trait Fields: Sized {
    const SLOTS: usize;
    /// The offset width of the type's stored record when a query that
    /// selects every field in order gets exactly that record (the type is
    /// read through views, hides nothing and adds nothing); 0 otherwise.
    const STORED_WIDTH: usize = 0;
    fn slots(registry: &mut Registry) -> PsszResult<Vec<Option<Field>>>;
    /// Scans the field unit `unit` (already read; `at` is the next unit).
    fn scan_slot(slot: usize, cx: &mut Context<'_>, unit: u16, at: &mut u32, end: u32, depth: u32) -> Res<FieldScan>;
    fn emit_slot(
        &self,
        slot: usize,
        cx: &mut Context<'_>,
        out: &mut Vec<u8>,
        unit: u16,
        at: &mut u32,
        record: &mut RecordState,
    ) -> Res<()>;
}

/// An object type.
pub trait Object: Fields {
    fn type_name() -> Cow<'static, str>;
    /// What the type is, for its SDL and introspection (the derive gives
    /// the type's doc comment). Not in the published schema's bytes.
    fn description() -> Option<String> {
        None
    }
}

/// The methods an `impl` block adds to an object type
/// (`#[psio::graphql_object(complex)]`), after the type's fields.
pub trait Methods: Sized {
    const SLOTS: usize;
    fn slots(registry: &mut Registry) -> PsszResult<Vec<Option<Field>>>;
    /// `slot` counts from this block's first method.
    fn scan_slot(slot: usize, cx: &mut Context<'_>, unit: u16, at: &mut u32, end: u32, depth: u32) -> Res<FieldScan>;
    fn emit_slot(
        &self,
        slot: usize,
        cx: &mut Context<'_>,
        out: &mut Vec<u8>,
        unit: u16,
        at: &mut u32,
        record: &mut RecordState,
    ) -> Res<()>;
}

impl<T: Fields> Fields for &T {
    const SLOTS: usize = T::SLOTS;
    fn slots(registry: &mut Registry) -> PsszResult<Vec<Option<Field>>> {
        T::slots(registry)
    }
    fn scan_slot(slot: usize, cx: &mut Context<'_>, unit: u16, at: &mut u32, end: u32, depth: u32) -> Res<FieldScan> {
        T::scan_slot(slot, cx, unit, at, end, depth)
    }
    fn emit_slot(
        &self,
        slot: usize,
        cx: &mut Context<'_>,
        out: &mut Vec<u8>,
        unit: u16,
        at: &mut u32,
        record: &mut RecordState,
    ) -> Res<()> {
        T::emit_slot(self, slot, cx, out, unit, at, record)
    }
}

/// One of several object types (`#[derive(GraphqlUnion)]` on an enum).
pub trait Union: Sized {
    const MEMBERS: usize;
    fn union_name() -> Cow<'static, str>;
    /// What the union is, for its SDL and introspection.
    fn union_description() -> Option<String> {
        None
    }
    /// The member object types, in variant order.
    fn members(registry: &mut Registry) -> PsszResult<Vec<u32>>;
    fn scan_member(index: usize, cx: &mut Context<'_>, begin: u32, end: u32, depth: u32) -> Res<Option<u64>>;
    fn index(&self) -> usize;
    fn emit_member(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()>;
}

pub struct FieldScan {
    pub fixed: Option<usize>,
    pub bound: Option<u64>,
    /// The field selects all of its stored value.
    pub identity: bool,
}

pub struct RecordState {
    fixed_start: usize,
    at: usize,
    keep_at: usize,   // `at` after the last field that is not an absent optional
    keep_out: usize,  // out.len() then
    width: usize,
}

pub const NO_FIELD: Invalid = Invalid("no such field");
/// Not a refusal of the query: a field's failure on its way to the nearest
/// nullable position ([`Context::rise`]).
pub const RISING: Invalid = Invalid("a field failed and nothing above it can be null");
pub const TOO_DEEP: Invalid = Invalid("selection sets nested too deeply");
pub const TOO_COSTLY: Invalid = Invalid("the query costs more than this service allows");
/// A field's arguments are given in ascending index, each at most once.
pub const ARGUMENT_ORDER: Invalid = Invalid("arguments out of order or given twice");
/// An argument value (an input object, at any depth) with members after
/// the ones its type has.
pub const UNKNOWN_MEMBERS: Invalid = Invalid("an argument value with fields its type does not have");
/// An argument value that is not a value of the argument's type.
pub const NOT_VALID: Invalid = Invalid("an argument value that is not valid");

/// An argument that gives a field's page size (`first` / `last`), and how
/// its value is read: an integer of `bytes` bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PageArg {
    /// The argument's index; -1: the field has no such argument.
    pub index: i8,
    pub bytes: u8,
    pub signed: bool,
}

impl PageArg {
    pub const NONE: PageArg = PageArg { index: -1, bytes: 0, signed: false };
    /// Argument `index`, of type `P`, when `P` is an `Int` (an integer of
    /// 8, 16 or 32 bits, or an optional one); otherwise none: a `first`
    /// that is anything else is not a page size.
    pub const fn of<P: Input>(index: usize) -> PageArg {
        match P::INTEGER {
            Some((bytes, signed)) if bytes <= 4 => PageArg { index: index as i8, bytes, signed },
            _ => PageArg::NONE,
        }
    }
}

/// What a field costs and which of its arguments give its page size.
#[derive(Clone, Copy)]
pub struct FieldCost {
    pub cost: u32,
    /// The arguments named `first` and `last`.
    pub first: PageArg,
    pub last: PageArg,
}

impl FieldCost {
    pub const PLAIN: FieldCost = FieldCost { cost: 1, first: PageArg::NONE, last: PageArg::NONE };
}

/// The scan of one field whose value is an `F`. `params`: how many arguments
/// the field takes.
#[allow(clippy::too_many_arguments)]
pub fn scan_field<F: Output + ?Sized>(
    cx: &mut Context<'_>,
    unit: u16,
    at: &mut u32,
    end: u32,
    depth: u32,
    params: usize,
    signature: u64,
    cost: FieldCost,
) -> Res<FieldScan> {
    cx.fold(signature);
    let mut length = 0;
    if unit & SET != 0 {
        if *at >= end {
            return Err(Invalid("truncated selection set"));
        }
        length = u32::from(cx.unit(*at));
        *at += 1;
    }
    let mut own_page = None;
    if unit & ARGS != 0 {
        if params == 0 {
            return Err(Invalid("arguments on a field that takes none"));
        }
        let args = *at;
        cx.skip_args(at, end, params)?;
        if cx.limits.max_complexity.is_some() {
            own_page = cx.page_size(args, cost);
        }
    }
    if length > end - *at {
        return Err(Invalid("a selection set longer than its parent"));
    }
    // The cost of what is selected beneath, times the page size of a list.
    let (above, inherited) = (cx.cost, cx.page.take());
    cx.cost = 0;
    let multiplier = if F::IS_LIST {
        u64::from(own_page.or(inherited).unwrap_or(cx.limits.default_list_size))
    } else {
        // Not a list: a page size is for the first list beneath (a connection's edges).
        cx.page = own_page;
        1
    };
    // A leaf leaves this as it is; an object or a union says what it found.
    cx.identity = true;
    let bound = F::scan(cx, unit & SET != 0, *at, *at + length, depth)?;
    cx.cost = above.saturating_add(u64::from(cost.cost)).saturating_add(cx.cost.saturating_mul(multiplier));
    cx.page = None;
    *at += length;
    Ok(FieldScan { fixed: F::FIXED, bound, identity: cx.identity && unit & ARGS == 0 })
}

/// The scan of a selection set on `T`: its width and fixed-region size are
/// recorded, its inferred bound returned.
pub fn scan_set<T: Object>(cx: &mut Context<'_>, begin: u32, end: u32, depth: u32) -> Res<Option<u64>> {
    if depth > MAX_DEPTH {
        return Err(TOO_DEEP);
    }
    if begin == end {
        return Err(Invalid("an empty selection set"));
    }
    let (mut words, mut rest, mut bounded) = (1u64, 0u64, true);
    let (mut fixed_bytes, mut slot_count) = (0u32, 0u32);
    // Whether the fields selected so far are the type's own, in order, whole.
    let (mut in_order, mut next_slot) = (true, 0usize);
    let mut at = begin;
    while at < end {
        let unit = cx.unit(at);
        at += 1;
        if unit & 0xC000 != 0 {
            return Err(NO_FIELD);
        }
        in_order = in_order && usize::from(unit & 0x0FFF) == next_slot;
        next_slot += 1;
        if unit & 0x0FFF == TYPENAME {
            if unit & (SET | ARGS) != 0 {
                return Err(NO_FIELD);
            }
            cx.fold(TYPENAME_SIGNATURE);
            // A string: one offset slot, no bound.
            words += 1;
            slot_count += 1;
            bounded = false;
            continue;
        }
        let field = T::scan_slot(usize::from(unit & 0x0FFF), cx, unit, &mut at, end, depth)?;
        in_order = in_order && field.identity;
        match field.fixed {
            Some(size) => {
                rest += size as u64;
                fixed_bytes += size as u32;
            }
            None => {
                words += 1;
                slot_count += 1;
                match field.bound {
                    Some(bound) => rest = rest.saturating_add(bound),
                    None => bounded = false,
                }
            }
        }
    }
    let width: u64 = if !bounded {
        4
    } else if words + rest <= 0xFF {
        1
    } else if 2 * words + rest <= 0xFFFF {
        2
    } else {
        4
    };
    let identity = in_order && next_slot == T::SLOTS && T::STORED_WIDTH != 0 && T::STORED_WIDTH as u64 == width;
    cx.identity = identity;
    cx.info[begin as usize] =
        SetInfo { width: width as u8, fixed: fixed_bytes + slot_count * width as u32, identity };
    Ok(bounded.then_some(words * width + rest))
}

fn put_width(out: &mut [u8], at: usize, value: usize, width: usize) {
    out[at..at + width].copy_from_slice(&(value as u64).to_le_bytes()[..width]);
}

/// Writes the value of one record field: inline when `F` is fixed, else an
/// offset slot and the payload.
pub fn emit_value<F: Output + ?Sized>(
    value: &F,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    begin: u32,
    end: u32,
    record: &mut RecordState,
) -> Res<()> {
    match F::FIXED {
        Some(size) => {
            let start = out.len();
            value.emit(cx, out, begin, end)?;
            if out.len() - start != size {
                return Err(Invalid("a fixed-size value of another size"));
            }
            out.copy_within(start.., record.at);
            out.truncate(start);
            record.at += size;
        }
        None => {
            let offset = out.len() - record.fixed_start;
            if record.width < 4 && offset >> (8 * record.width) != 0 {
                return Err(Invalid("an offset does not fit its width"));
            }
            put_width(out, record.at, offset, record.width);
            cx.slots.push(record.at as u32);
            record.at += record.width;
            value.emit(cx, out, begin, end)?;
            if F::NULLABLE && cx.absent {
                return Ok(());  // a candidate for trailing pruning
            }
        }
    }
    record.keep_at = record.at;
    record.keep_out = out.len();
    Ok(())
}

/// A field without arguments: reads the selection-set length and writes `value`.
pub fn emit_member<F: Output + ?Sized>(
    value: &F,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    unit: u16,
    at: &mut u32,
    record: &mut RecordState,
) -> Res<()> {
    let length = if unit & SET != 0 {
        *at += 1;
        u32::from(cx.unit(*at - 1))
    } else {
        0
    };
    let begin = *at;
    *at += length;
    emit_value(value, cx, out, begin, begin + length, record)
}

/// Writes a record under the selection `[begin, end)`: `field` writes the
/// value of one slot.
fn emit_record(
    type_name: &str,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    begin: u32,
    end: u32,
    mut field: impl FnMut(&mut Context<'_>, &mut Vec<u8>, usize, u16, &mut u32, &mut RecordState) -> Res<()>,
) -> Res<()> {
    if out.len() > cx.limits.max_response_bytes {
        return Err(Invalid("the response is larger than this service allows"));
    }
    let info = cx.info[begin as usize];
    let width = usize::from(info.width);
    let header = out.len();
    let slot_base = cx.slots.len();
    out.resize(header + width + info.fixed as usize, 0);
    let start = header + width;
    let mut record = RecordState { fixed_start: start, at: start, keep_at: start, keep_out: out.len(), width };
    let mut at = begin;
    while at < end {
        let unit = cx.unit(at);
        cx.path.push(at);
        at += 1;
        if unit & 0x0FFF == TYPENAME {
            emit_value::<str>(type_name, cx, out, at, at, &mut record)?;
        } else {
            field(cx, out, usize::from(unit & 0x0FFF), unit, &mut at, &mut record)?;
        }
        cx.path.pop();
        // Whatever the field wrote: a value of any kind and size.
        if out.len() > cx.limits.max_response_bytes {
            return Err(TOO_LARGE);
        }
    }
    if record.keep_at != record.at {
        // Trailing absent optionals are not written (docs/pssz-spec.md 7.2):
        // drop their slots and selector bytes, and move the offsets that remain.
        let cut = record.at - record.keep_at;
        out.truncate(record.keep_out);
        out.copy_within(record.at.., record.keep_at);
        out.truncate(out.len() - cut);
        for i in slot_base..cx.slots.len() {
            let slot = cx.slots[i] as usize;
            if slot < record.keep_at {
                let mut raw = [0u8; 8];
                raw[..width].copy_from_slice(&out[slot..slot + width]);
                put_width(out, slot, u64::from_le_bytes(raw) as usize - cut, width);
            }
        }
    }
    cx.slots.truncate(slot_base);
    put_width(out, header, record.keep_at - record.fixed_start, width);
    Ok(())
}

/// Writes `value` (an object) under the selection `[begin, end)`.
pub fn emit_set<T: Object>(value: &T, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()> {
    emit_record(&<T as Object>::type_name(), cx, out, begin, end, |cx, out, slot, unit, at, record| {
        value.emit_slot(slot, cx, out, unit, at, record)
    })
}

/// A stored row that is not what its type says.
pub const STORED_ROW: Invalid = Invalid("a stored row is not a value of its type");

/// Writes the object a view is of under the selection `[begin, end)`: the
/// selected fields are copied from the stored row, which is not decoded.
/// When the selection is the whole record, the row is copied as it is.
pub fn emit_view_set<T: ViewFields>(
    view: PsszView<'_, T>,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    begin: u32,
    end: u32,
) -> Res<()> {
    let info = cx.info[begin as usize];
    if info.identity {
        // The row may have been written by a later version of the type, with
        // fields after the ones this version lists: those are not selected,
        // so such a row is written field by field.
        let (bytes, width) = (view.bytes(), usize::from(info.width));
        let header = bytes.get(..width).ok_or(STORED_ROW)?;
        let written = header.iter().rev().fold(0usize, |acc, byte| (acc << 8) | usize::from(*byte));
        if written <= info.fixed as usize {
            if out.len() > cx.limits.max_response_bytes {
                return Err(Invalid("the response is larger than this service allows"));
            }
            out.extend_from_slice(bytes);
            return Ok(());
        }
    }
    emit_record(&<T as Object>::type_name(), cx, out, begin, end, |cx, out, slot, unit, at, record| {
        T::emit_view_slot(&view, slot, cx, out, unit, at, record)
    })
}

/// A field without arguments, from a view of its stored value.
pub fn emit_view_member<F: ViewOutput>(
    view: PsszView<'_, F>,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    unit: u16,
    at: &mut u32,
    record: &mut RecordState,
) -> Res<()> {
    emit_member(&view, cx, out, unit, at, record)
}

/// `Output::scan` of an object type.
pub fn scan_object<T: Object>(cx: &mut Context<'_>, has_set: bool, begin: u32, end: u32, depth: u32) -> Res<Option<u64>> {
    if !has_set {
        return Err(Invalid("an object without a selection set"));
    }
    scan_set::<T>(cx, begin, end, depth + 1)
}

/// `Output::scan` of a union type: one block per selected member.
pub fn scan_union<U: Union>(cx: &mut Context<'_>, has_set: bool, begin: u32, end: u32, depth: u32) -> Res<Option<u64>> {
    if !has_set {
        return Err(Invalid("a union without a selection set"));
    }
    // A member nothing is selected on is an empty record: one byte.
    let mut widest = Some(1u64);
    let mut last: Option<usize> = None;
    let mut at = begin;
    while at < end {
        let unit = cx.unit(at);
        let index = usize::from(unit & 0x0FFF);
        if unit & 0xF000 != ON || index >= U::MEMBERS || last.is_some_and(|last| index <= last) || at + 1 >= end {
            return Err(Invalid("a union needs one type condition per member, in order"));
        }
        let length = u32::from(cx.unit(at + 1));
        at += 2;
        if length == 0 || length > end - at {
            return Err(Invalid("a selection set longer than its parent"));
        }
        cx.fold(member_signature(index));
        let bound = U::scan_member(index, cx, at, at + length, depth + 1)?;
        widest = match (widest, bound) {
            (Some(a), Some(b)) => Some(a.max(b)),
            _ => None,
        };
        at += length;
        last = Some(index);
    }
    cx.identity = false;
    Ok(widest.map(|bound| bound + 1))
}

/// `Output::emit` of a union type: the member's index, then the member under
/// its own selection (an empty record when nothing is selected on it).
pub fn emit_union<U: Union>(value: &U, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()> {
    let index = value.index();
    out.push(index as u8);
    let mut at = begin;
    while at < end {
        let length = u32::from(cx.unit(at + 1));
        if usize::from(cx.unit(at) & 0x0FFF) == index {
            return value.emit_member(cx, out, at + 2, at + 2 + length);
        }
        at += 2 + length;
    }
    out.push(0);
    Ok(())
}

// ── Views of stored rows ────────────────────────────────────────────────────

/// A type that can be a field's value through a view of its stored bytes
/// (`PsszView<T>`): nothing is decoded, the selected parts are copied.
pub trait ViewOutput: Output + Sized {
    /// The stored bytes are the response's bytes whatever is selected: a
    /// leaf, or an optional or a list of one.
    const VERBATIM: bool;
    /// Every stored value of the type has a JSON text, so a record holding
    /// one may be copied whole without a look. A float does not: one that
    /// is not finite is a field error.
    const SPLICE: bool = true;
    /// Whether the stored value is an absent optional.
    fn view_absent(_view: PsszView<'_, Self>) -> Res<bool> {
        Ok(false)
    }
    fn emit_view(view: PsszView<'_, Self>, cx: &mut Context<'_>, out: &mut Vec<u8>, begin: u32, end: u32) -> Res<()>;
}

/// An object type read through a view (`#[graphql(view)]` on the derive).
pub trait ViewFields: Object + ViewOutput {
    fn emit_view_slot(
        view: &PsszView<'_, Self>,
        slot: usize,
        cx: &mut Context<'_>,
        out: &mut Vec<u8>,
        unit: u16,
        at: &mut u32,
        record: &mut RecordState,
    ) -> Res<()>;
}

impl<T: ViewOutput> Output for PsszView<'_, T> {
    const FIXED: Option<usize> = T::FIXED;
    const CAN_BE_EMPTY: bool = T::CAN_BE_EMPTY;
    const NULLABLE: bool = T::NULLABLE;
    const WIRE: u64 = T::WIRE;
    const IS_LIST: bool = T::IS_LIST;
    const KEY: u64 = T::KEY;
    fn type_name() -> Cow<'static, str> {
        T::type_name()
    }
    fn compose_name() -> String {
        T::compose_name()
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        T::field_type(registry)
    }
    fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
        T::scan(cx, has_set, b, e, d)
    }
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
        if T::VERBATIM {
            if T::NULLABLE {
                cx.absent = T::view_absent(*self)?;
            }
            out.extend_from_slice(self.bytes());
            return Ok(());
        }
        T::emit_view(*self, cx, out, b, e)
    }
}

/// Makes a leaf type usable through a view: its stored bytes are its value.
#[macro_export]
macro_rules! graphql_view_scalar {
    ($($ty:ty),* $(,)?) => {$(
        impl $crate::graphql::exec::ViewOutput for $ty {
            const VERBATIM: bool = true;
            fn emit_view(
                view: $crate::PsszView<'_, Self>,
                _cx: &mut $crate::graphql::Context<'_>,
                out: &mut ::std::vec::Vec<u8>,
                _begin: u32,
                _end: u32,
            ) -> $crate::graphql::Res<()> {
                out.extend_from_slice(view.bytes());
                ::core::result::Result::Ok(())
            }
        }
    )*};
}
crate::graphql_view_scalar!(u8, u16, u32, u64, i8, i16, i32, i64, bool, String, crate::pssz::RawString, crate::pssz::Uint256);

macro_rules! float_view {
    ($($ty:ty),*) => {$(
        impl ViewOutput for $ty {
            // Not verbatim: a stored float that is not finite has no text.
            const VERBATIM: bool = false;
            const SPLICE: bool = false;
            fn emit_view(view: PsszView<'_, Self>, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
                let bytes = view.bytes().try_into().map_err(|_| STORED_ROW)?;
                <$ty>::from_le_bytes(bytes).emit(cx, out, b, e)
            }
        }
    )*};
}
float_view!(f32, f64);

impl<T: ViewOutput + PsszPack<Pssz> + 'static> ViewOutput for Option<T> {
    const VERBATIM: bool = T::VERBATIM;
    const SPLICE: bool = T::SPLICE;
    fn view_absent(view: PsszView<'_, Self>) -> Res<bool> {
        view.try_has_value().map(|has| !has).map_err(|_| STORED_ROW)
    }
    fn emit_view(view: PsszView<'_, Self>, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
        let present = view.try_has_value().map_err(|_| STORED_ROW)?;
        emit_optional_with(present, T::CAN_BE_EMPTY, cx, out, |cx, out| view.unwrap().emit(cx, out, b, e))
    }
}

impl<T: ViewOutput + PsszPack<Pssz> + 'static> ViewOutput for Vec<T> {
    const VERBATIM: bool = T::VERBATIM;
    const SPLICE: bool = T::SPLICE;
    fn emit_view(view: PsszView<'_, Self>, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
        let count = view.try_len().map_err(|_| STORED_ROW)?;
        emit_list_with(count, T::FIXED.is_some(), cx, out, |i, cx, out| {
            view.try_get(i).map_err(|_| STORED_ROW)?.emit(cx, out, b, e)
        })
    }
}

// Leaves: written by their own PSSZ encoding.
#[doc(hidden)]
pub fn leaf_scan<T: PsszPack<Pssz> + ?Sized>(has_set: bool) -> Res<Option<u64>> {
    if has_set {
        return Err(Invalid("a selection set on a value that has no fields"));
    }
    Ok(if T::IS_FIXED_SIZE { Some(T::FIXED_SIZE as u64) } else { T::AUTO_BOUND.map(|b| b as u64) })
}

/// Makes a type a leaf: a field or argument value with no selection set,
/// encoded as its PSSZ. The type needs `PsszPack`, `PsszUnpack` and
/// `ToPsszSchema`. `graphql_scalar!(Money)` names the scalar `Money`;
/// `graphql_scalar!(Money as "Decimal")` names it `Decimal`.
///
/// After either form, `doc = ".."` describes the scalar and
/// `specified_by = ".."` gives the URL of its specification, in that order:
/// `graphql_scalar!(Money as "Decimal", doc = "An amount.", specified_by = "https://..")`.
/// Both are for the SDL (`@specifiedBy`) and introspection
/// (`specifiedByURL`) only: neither is in the published schema's bytes.
#[macro_export]
macro_rules! graphql_scalar {
    (@impl $ty:ty, $name:expr, $doc:expr, $url:expr) => {
        impl $crate::graphql::Output for $ty {
            const FIXED: ::core::option::Option<usize> =
                if <$ty as $crate::pssz::PsszPack<$crate::Pssz>>::IS_FIXED_SIZE {
                    ::core::option::Option::Some(<$ty as $crate::pssz::PsszPack<$crate::Pssz>>::FIXED_SIZE)
                } else {
                    ::core::option::Option::None
                };
            const CAN_BE_EMPTY: bool = <$ty as $crate::pssz::PsszPack<$crate::Pssz>>::MIN_ENCODED_SIZE == 0;
            const WIRE: u64 = $crate::graphql::exec::wire_signature::<$ty>();
            const KEY: u64 = $crate::graphql::exec::type_key(::core::concat!(
                ::core::module_path!(),
                "::",
                ::core::stringify!($ty)
            ));
            fn type_name() -> ::std::borrow::Cow<'static, str> {
                ::std::borrow::Cow::Borrowed($name)
            }
            fn field_type(
                registry: &mut $crate::graphql::Registry,
            ) -> $crate::pssz::PsszResult<$crate::graphql::FieldType> {
                registry.describe_scalar($name, $doc, $url);
                ::core::result::Result::Ok($crate::graphql::FieldType::Leaf {
                    name: ::std::string::String::from($name),
                    wire: <$ty as $crate::pssz::schema_ir::ToPsszSchema>::schema(&mut registry.ir)?,
                })
            }
            fn scan(
                _cx: &mut $crate::graphql::Context<'_>,
                has_set: bool,
                _begin: u32,
                _end: u32,
                _depth: u32,
            ) -> $crate::graphql::Res<::core::option::Option<u64>> {
                $crate::graphql::exec::leaf_scan::<$ty>(has_set)
            }
            fn emit(
                &self,
                _cx: &mut $crate::graphql::Context<'_>,
                out: &mut ::std::vec::Vec<u8>,
                _begin: u32,
                _end: u32,
            ) -> $crate::graphql::Res<()> {
                <$ty as $crate::pssz::PsszPack<$crate::Pssz>>::pssz_pack_checked(self, out)
                    .map_err(|_| $crate::graphql::Invalid("a value that cannot be encoded"))
            }
        }
        impl $crate::graphql::Input for $ty {
            fn arg(
                registry: &mut $crate::graphql::Registry,
            ) -> $crate::pssz::PsszResult<($crate::pssz::schema_ir::AnyType, bool)> {
                registry.describe_scalar($name, $doc, $url);
                ::core::result::Result::Ok((
                    <$ty as $crate::pssz::schema_ir::ToPsszSchema>::schema(&mut registry.ir)?,
                    false,
                ))
            }
            const WIRE: u64 = $crate::graphql::exec::wire_signature::<$ty>();
            fn gql_type() -> ::std::string::String {
                ::std::string::String::from($name)
            }
            fn read(cx: &$crate::graphql::Context<'_>, src: u8, small: u8, heap: usize) -> $crate::graphql::Res<Self> {
                $crate::graphql::exec::read_pssz::<$ty>(cx, src, small, heap)
            }
        }
    };
    ($ty:ty as $name:expr) => {
        $crate::graphql_scalar!(@impl $ty, $name, ::core::option::Option::None, ::core::option::Option::None);
    };
    ($ty:ty as $name:expr, doc = $doc:expr) => {
        $crate::graphql_scalar!(@impl $ty, $name, ::core::option::Option::Some($doc), ::core::option::Option::None);
    };
    ($ty:ty as $name:expr, specified_by = $url:expr) => {
        $crate::graphql_scalar!(@impl $ty, $name, ::core::option::Option::None, ::core::option::Option::Some($url));
    };
    ($ty:ty as $name:expr, doc = $doc:expr, specified_by = $url:expr) => {
        $crate::graphql_scalar!(@impl $ty, $name, ::core::option::Option::Some($doc), ::core::option::Option::Some($url));
    };
    ($ty:ident) => {
        $crate::graphql_scalar!($ty as ::core::stringify!($ty));
    };
    ($ty:ident, $($more:tt)+) => {
        $crate::graphql_scalar!($ty as ::core::stringify!($ty), $($more)+);
    };
}

/// Why a value has no JSON text, as a field error says it (the response is
/// read as JSON, so such a value cannot be in it).
fn no_text<T: crate::json::JsonText>(value: &T) -> String {
    let mut writer = crate::json::Writer::new(true);
    let why = match value.write_json(&mut writer) {
        Err(error) => error.what.to_string(),
        Ok(()) => String::from("the value has no text"),
    };
    format!("Cannot represent value: {}", why.split_once(": ").map_or(why.as_str(), |(_, rest)| rest))
}

macro_rules! number_leaf {
    ($($ty:ty => $name:literal, $small:expr, $finite:expr, $integer:expr);* $(;)?) => {$(
        impl Output for $ty {
            const FIXED: Option<usize> = Some(::core::mem::size_of::<$ty>());
            const CAN_BE_EMPTY: bool = false;
            const WIRE: u64 = wire_signature::<$ty>();
            const KEY: u64 = type_key(stringify!($ty));
            fn type_name() -> Cow<'static, str> {
                Cow::Borrowed($name)
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(FieldType::Leaf { name: $name.into(), wire: <$ty as ToPsszSchema>::schema(&mut registry.ir)? })
            }
            fn scan(_cx: &mut Context<'_>, has_set: bool, _b: u32, _e: u32, _d: u32) -> Res<Option<u64>> {
                leaf_scan::<$ty>(has_set)
            }
            #[inline]
            fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, _b: u32, _e: u32) -> Res<()> {
                #[allow(clippy::redundant_closure_call)]
                if !($finite)(*self) {
                    return cx.rise(no_text(self));
                }
                out.extend_from_slice(&self.to_le_bytes());
                Ok(())
            }
        }
        impl Input for $ty {
            fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)> {
                Ok((<$ty as ToPsszSchema>::schema(&mut registry.ir)?, false))
            }
            const WIRE: u64 = wire_signature::<$ty>();
            const INTEGER: Option<(u8, bool)> = $integer;
            fn gql_type() -> String {
                $name.into()
            }
            fn read(cx: &Context<'_>, src: u8, small: u8, heap: usize) -> Res<Self> {
                #[allow(clippy::redundant_closure_call)]
                if src == 0 {
                    return ($small)(small).ok_or(Invalid("an integer argument out of range"));
                }
                read_pssz::<$ty>(cx, src, small, heap)
            }
        }
    )*};
}
number_leaf! {
    u8 => "Int", |s: u8| Some(s), |_v: u8| true, Some((1, false));
    u16 => "Int", |s: u8| Some(u16::from(s)), |_v: u16| true, Some((2, false));
    u32 => "Int", |s: u8| Some(u32::from(s)), |_v: u32| true, Some((4, false));
    u64 => "UInt64", |s: u8| Some(u64::from(s)), |_v: u64| true, Some((8, false));
    i8 => "Int", |s: u8| i8::try_from(s).ok(), |_v: i8| true, Some((1, true));
    i16 => "Int", |s: u8| Some(i16::from(s)), |_v: i16| true, Some((2, true));
    i32 => "Int", |s: u8| Some(i32::from(s)), |_v: i32| true, Some((4, true));
    i64 => "Int64", |s: u8| Some(i64::from(s)), |_v: i64| true, Some((8, true));
    f32 => "Float", |_s: u8| None::<f32>, |v: f32| v.is_finite(), None;
    f64 => "Float", |_s: u8| None::<f64>, |v: f64| v.is_finite(), None;
}

// PSIO's time values: leaves, written as their tick count and read as text
// by the schema (docs/time.md).
macro_rules! time_leaf {
    ($($ty:ident => $name:literal),*) => {$(
        impl<U: crate::time::Unit, R: crate::time::Tick> Output for crate::time::$ty<U, R>
        where
            Self: PsszPack<Pssz> + ToPsszSchema,
        {
            const FIXED: Option<usize> =
                if <Self as PsszPack<Pssz>>::IS_FIXED_SIZE { Some(<Self as PsszPack<Pssz>>::FIXED_SIZE) } else { None };
            const CAN_BE_EMPTY: bool = <Self as PsszPack<Pssz>>::MIN_ENCODED_SIZE == 0;
            const WIRE: u64 = wire_signature::<Self>();
            const KEY: u64 = join_key(
                join_key(join_key(type_key(concat!("time::", stringify!($ty))), 1 + U::NUM), 1 + U::DEN),
                1 + R::BITS as u64 * 2 + R::SIGNED as u64,
            );
            fn type_name() -> Cow<'static, str> {
                Cow::Borrowed($name)
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(FieldType::Leaf { name: $name.into(), wire: <Self as ToPsszSchema>::schema(&mut registry.ir)? })
            }
            fn scan(_cx: &mut Context<'_>, has_set: bool, _b: u32, _e: u32, _d: u32) -> Res<Option<u64>> {
                leaf_scan::<Self>(has_set)
            }
            fn emit(&self, _cx: &mut Context<'_>, out: &mut Vec<u8>, _b: u32, _e: u32) -> Res<()> {
                self.pssz_pack_checked(out).map_err(|_| Invalid("a value that cannot be encoded"))
            }
        }
        impl<U: crate::time::Unit, R: crate::time::Tick> Input for crate::time::$ty<U, R>
        where
            Self: PsszPack<Pssz> + PsszUnpack<Pssz> + ToPsszSchema,
        {
            fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)> {
                Ok((<Self as ToPsszSchema>::schema(&mut registry.ir)?, false))
            }
            const WIRE: u64 = wire_signature::<Self>();
            fn gql_type() -> String {
                $name.into()
            }
            fn read(cx: &Context<'_>, src: u8, _small: u8, heap: usize) -> Res<Self> {
                // Never an immediate: the text of a time is not a small integer.
                read_pssz::<Self>(cx, if src == 0 { 3 } else { src }, 0, heap)
            }
        }
    )*};
}
time_leaf!(TimePoint => "DateTime", Duration => "Duration", MonotonicPoint => "Monotonic");

crate::graphql_scalar!(bool as "Boolean");
crate::graphql_scalar!(crate::pssz::RawString as "RawString");
crate::graphql_scalar!(crate::pssz::Uint256 as "UInt256");

// The bounded strings: a leaf per bound, named as their async-graphql
// scalars are (`BoundedString_32`).
macro_rules! bounded_leaf {
    ($($ty:ident => $prefix:literal),*) => {$(
        impl<const N: usize> Output for crate::pssz::$ty<N>
        where
            Self: PsszPack<Pssz> + ToPsszSchema,
        {
            const FIXED: Option<usize> =
                if <Self as PsszPack<Pssz>>::IS_FIXED_SIZE { Some(<Self as PsszPack<Pssz>>::FIXED_SIZE) } else { None };
            const CAN_BE_EMPTY: bool = <Self as PsszPack<Pssz>>::MIN_ENCODED_SIZE == 0;
            const WIRE: u64 = wire_signature::<Self>();
            const KEY: u64 = join_key(type_key($prefix), 1 + N as u64);
            fn type_name() -> Cow<'static, str> {
                Cow::Owned(format!("{}_{N}", $prefix))
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(FieldType::Leaf {
                    name: format!("{}_{N}", $prefix),
                    wire: <Self as ToPsszSchema>::schema(&mut registry.ir)?,
                })
            }
            fn scan(_cx: &mut Context<'_>, has_set: bool, _b: u32, _e: u32, _d: u32) -> Res<Option<u64>> {
                leaf_scan::<Self>(has_set)
            }
            fn emit(&self, _cx: &mut Context<'_>, out: &mut Vec<u8>, _b: u32, _e: u32) -> Res<()> {
                self.pssz_pack_checked(out).map_err(|_| Invalid("a value that cannot be encoded"))
            }
        }
        impl<const N: usize> Input for crate::pssz::$ty<N>
        where
            Self: PsszPack<Pssz> + PsszUnpack<Pssz> + ToPsszSchema,
        {
            const WIRE: u64 = wire_signature::<Self>();
            fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)> {
                Ok((<Self as ToPsszSchema>::schema(&mut registry.ir)?, false))
            }
            fn gql_type() -> String {
                format!("{}_{N}", $prefix)
            }
            fn read(cx: &Context<'_>, src: u8, _small: u8, heap: usize) -> Res<Self> {
                read_pssz::<Self>(cx, if src == 0 { 3 } else { src }, 0, heap)
            }
        }
    )*};
}
bounded_leaf!(BoundedString => "BoundedString", BoundedRawString => "BoundedRawString");
crate::graphql_scalar!(String as "String");

impl Output for str {
    const FIXED: Option<usize> = None;
    const CAN_BE_EMPTY: bool = true;
    const WIRE: u64 = <String as Output>::WIRE;
    const KEY: u64 = type_key("str");
    fn type_name() -> Cow<'static, str> {
        Cow::Borrowed("String")
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        <String as Output>::field_type(registry)
    }
    fn scan(_cx: &mut Context<'_>, has_set: bool, _b: u32, _e: u32, _d: u32) -> Res<Option<u64>> {
        leaf_scan::<String>(has_set)
    }
    fn emit(&self, _cx: &mut Context<'_>, out: &mut Vec<u8>, _b: u32, _e: u32) -> Res<()> {
        out.extend_from_slice(self.as_bytes());
        Ok(())
    }
}

macro_rules! pointer_output {
    ($($ty:ty),*) => {$(
        impl<T: Output + ?Sized> Output for $ty {
            const FIXED: Option<usize> = T::FIXED;
            const CAN_BE_EMPTY: bool = T::CAN_BE_EMPTY;
            const NULLABLE: bool = T::NULLABLE;
            const WIRE: u64 = T::WIRE;
            const IS_LIST: bool = T::IS_LIST;
            const KEY: u64 = T::KEY;
            fn is_absent(&self) -> bool {
                T::is_absent(self)
            }
            fn type_name() -> Cow<'static, str> {
                T::type_name()
            }
            fn compose_name() -> String {
                T::compose_name()
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                T::field_type(registry)
            }
            fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
                T::scan(cx, has_set, b, e, d)
            }
            fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
                T::emit(self, cx, out, b, e)
            }
        }
    )*};
}
pointer_output!(&T, Box<T>, std::rc::Rc<T>, std::sync::Arc<T>);

fn emit_optional<T: Output>(value: Option<&T>, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
    emit_optional_with(value.is_some(), T::CAN_BE_EMPTY, cx, out, |cx, out| match value {
        Some(inner) => inner.emit(cx, out, b, e),
        None => Ok(()),
    })
}

/// An optional: its selector byte when the inner value can be empty, then
/// the inner value, written by `inner`. A failure rising from the inner
/// value stops here: the optional is absent instead.
fn emit_optional_with(
    present: bool,
    selector: bool,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    inner: impl FnOnce(&mut Context<'_>, &mut Vec<u8>) -> Res<()>,
) -> Res<()> {
    if !present {
        if selector {
            out.push(0);
        }
        cx.absent = true;
        return Ok(());
    }
    let (mark, slots, path) = (out.len(), cx.slots.len(), cx.path.len());
    if selector {
        out.push(1);
    }
    match inner(cx, out) {
        Ok(()) => {
            cx.absent = false;
            Ok(())
        }
        Err(RISING) => {
            out.truncate(mark);
            cx.slots.truncate(slots);
            cx.path.truncate(path);
            if selector {
                out.push(0);
            }
            cx.absent = true;
            Ok(())
        }
        Err(refused) => Err(refused),
    }
}

impl<T: Output> Output for Option<T> {
    const FIXED: Option<usize> = None;
    const CAN_BE_EMPTY: bool = !T::CAN_BE_EMPTY;
    const NULLABLE: bool = true;
    const WIRE: u64 = fold(T::WIRE, 0x6f70);
    const IS_LIST: bool = T::IS_LIST;
    const KEY: u64 = join_key(T::KEY, 0x6f70);
    fn is_absent(&self) -> bool {
        self.is_none()
    }
    fn type_name() -> Cow<'static, str> {
        T::type_name()
    }
    fn compose_name() -> String {
        format!("Optional{}", T::compose_name())
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        Ok(FieldType::Option(Box::new(T::field_type(registry)?)))
    }
    fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
        Ok(T::scan(cx, has_set, b, e, d)?.map(|bound| bound + 1))
    }
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
        emit_optional(self.as_ref(), cx, out, b, e)
    }
}

/// What a failed field reports. (Not every error type has a `Display`:
/// async-graphql's does not, so this is a trait of its own.)
pub trait ErrorText {
    fn error_text(&self) -> String;
}
macro_rules! error_text {
    ($($ty:ty),*) => {$(
        impl ErrorText for $ty {
            fn error_text(&self) -> String {
                self.to_string()
            }
        }
    )*};
}
error_text!(String, &str, Cow<'_, str>, PsszError, Box<dyn std::error::Error>, Box<dyn std::error::Error + Send + Sync>);

/// The value of a resolver written as `async fn` that never waits: the code
/// of a service that asks its host synchronously. One that does wait is a
/// refused query, not a hang.
pub fn now<F: std::future::Future>(future: F) -> Res<F::Output> {
    let mut future = std::pin::pin!(future);
    let mut context = std::task::Context::from_waker(std::task::Waker::noop());
    match future.as_mut().poll(&mut context) {
        std::task::Poll::Ready(value) => Ok(value),
        std::task::Poll::Pending => Err(Invalid("a field's resolver waited")),
    }
}

/// A field that can fail: `Err` is a null field and a field error.
impl<T: Output, E: ErrorText> Output for Result<T, E> {
    const FIXED: Option<usize> = None;
    const CAN_BE_EMPTY: bool = !T::CAN_BE_EMPTY;
    const NULLABLE: bool = true;
    const WIRE: u64 = fold(T::WIRE, 0x6f70);
    const IS_LIST: bool = T::IS_LIST;
    const KEY: u64 = join_key(T::KEY, 0x7273);
    fn is_absent(&self) -> bool {
        self.is_err()
    }
    fn type_name() -> Cow<'static, str> {
        T::type_name()
    }
    fn compose_name() -> String {
        format!("Optional{}", T::compose_name())
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        Ok(FieldType::Option(Box::new(T::field_type(registry)?)))
    }
    fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
        Ok(T::scan(cx, has_set, b, e, d)?.map(|bound| bound + 1))
    }
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
        if let Err(error) = self {
            cx.field_error(error.error_text());
        }
        emit_optional(self.as_ref().ok(), cx, out, b, e)
    }
}

fn emit_list<'a, T: Output + 'a>(
    items: impl ExactSizeIterator<Item = &'a T>,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    b: u32,
    e: u32,
) -> Res<()> {
    let mut items = items;
    emit_list_with(items.len(), T::FIXED.is_some(), cx, out, |_, cx, out| match items.next() {
        Some(item) => item.emit(cx, out, b, e),
        None => Ok(()),
    })
}

/// A list of `count` elements, each written by `element`. Elements of a
/// fixed size follow one another; otherwise a table of 4-byte offsets,
/// relative to the start of the table, comes first (an unbounded list).
fn emit_list_with(
    count: usize,
    fixed: bool,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    mut element: impl FnMut(usize, &mut Context<'_>, &mut Vec<u8>) -> Res<()>,
) -> Res<()> {
    if fixed {
        for i in 0..count {
            if out.len() > cx.limits.max_response_bytes {
                return Err(TOO_LARGE);
            }
            element(i, cx, out)?;
        }
        return Ok(());
    }
    if count as u64 >= u64::from(INDEX) {
        return Err(Invalid("a list larger than its offsets can address"));
    }
    let table = out.len();
    out.resize(table + 4 * count, 0);
    for i in 0..count {
        let offset = out.len() - table;
        if offset > u32::MAX as usize {
            return Err(Invalid("a list larger than its offsets can address"));
        }
        if out.len() > cx.limits.max_response_bytes {
            return Err(Invalid("the response is larger than this service allows"));
        }
        put_width(out, table + 4 * i, offset, 4);
        cx.path.push(INDEX | i as u32);
        element(i, cx, out)?;
        cx.path.pop();
    }
    Ok(())
}

macro_rules! list_output {
    ($([$($more:ident)?] $ty:ty),*) => {$(
        impl<T: Output $(, $more)?> Output for $ty {
            const FIXED: Option<usize> = None;
            const CAN_BE_EMPTY: bool = true;
            const WIRE: u64 = fold(T::WIRE, 0x6c69);
            const IS_LIST: bool = true;
            const KEY: u64 = join_key(T::KEY, 0x6c69);
            fn type_name() -> Cow<'static, str> {
                T::type_name()
            }
            fn compose_name() -> String {
                format!("{}List", T::compose_name())
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(FieldType::List(Box::new(T::field_type(registry)?)))
            }
            fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
                T::scan(cx, has_set, b, e, d)?;
                Ok(None)
            }
            fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
                emit_list(self.iter(), cx, out, b, e)
            }
        }
    )*};
}
list_output!([] Vec<T>, [] [T], [] std::collections::BTreeSet<T>, [S] std::collections::HashSet<T, S>);

// ── Tuples, maps and ids ────────────────────────────────────────────────────
//
// As C++ `psio::graphql` has them (docs/graphql.md):
//
// * a tuple whose elements are all one type is a list of them: `(i32, i32)`
//   is `[Int!]!`;
// * any other tuple is the object `Tuple_<A>_<B>…` with the fields `_0`,
//   `_1`, …: `(u32, String)` is `Tuple_Int_String`;
// * a map is the list of its entries, each the tuple `(key, value)`:
//   `[Tuple_<K>_<V>!]!`, or `[[K!]!]!` when the key and the value are one
//   type. A `BTreeMap` in key order (as `std::map`), a `HashMap` in no order
//   in particular (as `std::unordered_map`);
// * a set is the list of its members.
//
// "One type" is asked of [`Output::KEY`]: a tuple of a type that does not
// say what it is (a hand-written `Output` with no `KEY`) is an object.

/// What a field `_<index>` of a tuple folds into a query's signature.
pub const fn tuple_signature<T: Output>(index: u64) -> u64 {
    fold(fold(fold(0x5475_706c_655f, index), T::KEY), T::WIRE)
}

fn tuple_field<T: Output>(index: u64, registry: &mut Registry) -> PsszResult<Option<Field>> {
    Ok(Some(Field {
        name: format!("_{index}"),
        ty: T::field_type(registry)?,
        args: Vec::new(),
        signature: tuple_signature::<T>(index),
        description: None,
        deprecation: None,
    }))
}

/// Whether a tuple is a list of its elements.
trait TupleShape {
    const LIST: bool;
}

macro_rules! tuple_output {
    ($count:expr; $first:ident $(, $rest:ident $index:tt)*) => {
        impl<$first: Output $(, $rest: Output)*> TupleShape for ($first, $($rest,)*) {
            const LIST: bool = true $(&& $first::KEY != 0 && $first::KEY == $rest::KEY)*;
        }
        impl<$first: Output $(, $rest: Output)*> Fields for ($first, $($rest,)*) {
            const SLOTS: usize = $count;
            fn slots(registry: &mut Registry) -> PsszResult<Vec<Option<Field>>> {
                Ok(vec![tuple_field::<$first>(0, registry)? $(, tuple_field::<$rest>($index, registry)?)*])
            }
            fn scan_slot(slot: usize, cx: &mut Context<'_>, unit: u16, at: &mut u32, end: u32, depth: u32) -> Res<FieldScan> {
                match slot {
                    0 => scan_field::<$first>(cx, unit, at, end, depth, 0, tuple_signature::<$first>(0), FieldCost::PLAIN),
                    $($index => {
                        scan_field::<$rest>(cx, unit, at, end, depth, 0, tuple_signature::<$rest>($index), FieldCost::PLAIN)
                    })*
                    _ => Err(NO_FIELD),
                }
            }
            fn emit_slot(
                &self,
                slot: usize,
                cx: &mut Context<'_>,
                out: &mut Vec<u8>,
                unit: u16,
                at: &mut u32,
                record: &mut RecordState,
            ) -> Res<()> {
                match slot {
                    0 => emit_member(&self.0, cx, out, unit, at, record),
                    $($index => emit_member(&self.$index, cx, out, unit, at, record),)*
                    _ => Err(NO_FIELD),
                }
            }
        }
        impl<$first: Output $(, $rest: Output)*> Object for ($first, $($rest,)*) {
            fn type_name() -> Cow<'static, str> {
                #[allow(unused_mut)]
                let mut name = format!("Tuple_{}", $first::compose_name());
                $(
                    name.push('_');
                    name.push_str(&$rest::compose_name());
                )*
                Cow::Owned(name)
            }
        }
        impl<$first: Output $(, $rest: Output)*> Output for ($first, $($rest,)*) {
            const FIXED: Option<usize> = None;
            const CAN_BE_EMPTY: bool = <Self as TupleShape>::LIST;
            const WIRE: u64 = if <Self as TupleShape>::LIST { fold($first::WIRE, 0x6c69) } else { 0 };
            const IS_LIST: bool = <Self as TupleShape>::LIST;
            const KEY: u64 = join_keys(&[0x7470, $first::KEY $(, $rest::KEY)*]);
            fn type_name() -> Cow<'static, str> {
                if <Self as TupleShape>::LIST {
                    $first::type_name()
                } else {
                    <Self as Object>::type_name()
                }
            }
            fn compose_name() -> String {
                if <Self as TupleShape>::LIST {
                    format!("{}List", $first::compose_name())
                } else {
                    <Self as Object>::type_name().into_owned()
                }
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(if <Self as TupleShape>::LIST {
                    FieldType::List(Box::new($first::field_type(registry)?))
                } else {
                    FieldType::Object(registry.object::<Self>()?)
                })
            }
            fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
                if <Self as TupleShape>::LIST {
                    // One type: what is selected is checked once.
                    $first::scan(cx, has_set, b, e, d)?;
                    Ok(None)
                } else {
                    scan_object::<Self>(cx, has_set, b, e, d)
                }
            }
            fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
                if <Self as TupleShape>::LIST {
                    emit_list_with($count, $first::FIXED.is_some(), cx, out, |i, cx, out| match i {
                        0 => self.0.emit(cx, out, b, e),
                        $($index => self.$index.emit(cx, out, b, e),)*
                        _ => Ok(()),
                    })
                } else {
                    emit_set(self, cx, out, b, e)
                }
            }
        }
    };
}
tuple_output!(1; A);
tuple_output!(2; A, B 1);
tuple_output!(3; A, B 1, C 2);
tuple_output!(4; A, B 1, C 2, D 3);
tuple_output!(5; A, B 1, C 2, D 3, E 4);
tuple_output!(6; A, B 1, C 2, D 3, E 4, F 5);
tuple_output!(7; A, B 1, C 2, D 3, E 4, F 5, G 6);
tuple_output!(8; A, B 1, C 2, D 3, E 4, F 5, G 6, H 7);

macro_rules! map_output {
    ($([$($more:ident)?] $ty:ty),*) => {$(
        impl<K: Output, V: Output $(, $more)?> Output for $ty {
            const FIXED: Option<usize> = None;
            const CAN_BE_EMPTY: bool = true;
            const WIRE: u64 = fold(<(K, V) as Output>::WIRE, 0x6c69);
            const IS_LIST: bool = true;
            const KEY: u64 = join_key(<(K, V) as Output>::KEY, 0x6d70);
            fn type_name() -> Cow<'static, str> {
                <(K, V) as Output>::type_name()
            }
            fn compose_name() -> String {
                format!("{}List", <(K, V) as Output>::compose_name())
            }
            fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
                Ok(FieldType::List(Box::new(<(K, V) as Output>::field_type(registry)?)))
            }
            fn scan(cx: &mut Context<'_>, has_set: bool, b: u32, e: u32, d: u32) -> Res<Option<u64>> {
                <(K, V) as Output>::scan(cx, has_set, b, e, d)?;
                Ok(None)
            }
            fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, b: u32, e: u32) -> Res<()> {
                let mut entries = self.iter();
                // An entry is never of a fixed size: a list or a record.
                emit_list_with(self.len(), false, cx, out, |_, cx, out| match entries.next() {
                    Some(entry) => entry.emit(cx, out, b, e),
                    None => Ok(()),
                })
            }
        }
    )*};
}
map_output!([] std::collections::BTreeMap<K, V>, [S] std::collections::HashMap<K, V, S>);

/// A value that can be a GraphQL `ID`: an integer (its digits) or a string.
pub trait IdValue {
    /// An `Option`: the field is `ID`, not `ID!`.
    const NULLABLE: bool = false;
    const WIRE: u64;
    const KEY: u64;
    /// The text of the id; `None`: null.
    fn id_text(&self) -> Option<Cow<'_, str>>;
}
macro_rules! integer_id {
    ($($ty:ty),*) => {$(
        impl IdValue for $ty {
            const WIRE: u64 = <$ty as Output>::WIRE;
            const KEY: u64 = <$ty as Output>::KEY;
            fn id_text(&self) -> Option<Cow<'_, str>> {
                Some(Cow::Owned(self.to_string()))
            }
        }
    )*};
}
integer_id!(u8, u16, u32, u64, i8, i16, i32, i64);
impl IdValue for str {
    const WIRE: u64 = <str as Output>::WIRE;
    const KEY: u64 = <str as Output>::KEY;
    fn id_text(&self) -> Option<Cow<'_, str>> {
        Some(Cow::Borrowed(self))
    }
}
impl IdValue for String {
    const WIRE: u64 = <String as Output>::WIRE;
    const KEY: u64 = <String as Output>::KEY;
    fn id_text(&self) -> Option<Cow<'_, str>> {
        Some(Cow::Borrowed(self))
    }
}
impl<T: IdValue + ?Sized> IdValue for &T {
    const NULLABLE: bool = T::NULLABLE;
    const WIRE: u64 = T::WIRE;
    const KEY: u64 = T::KEY;
    fn id_text(&self) -> Option<Cow<'_, str>> {
        T::id_text(self)
    }
}
impl<T: IdValue> IdValue for Option<T> {
    const NULLABLE: bool = true;
    const WIRE: u64 = fold(T::WIRE, 0x6f70);
    const KEY: u64 = join_key(T::KEY, 0x6f70);
    fn id_text(&self) -> Option<Cow<'_, str>> {
        self.as_ref().and_then(T::id_text)
    }
}

/// A field marked `#[graphql(id)]`: the scalar `ID`, a string on the wire
/// whatever the field holds (as a member annotated `psio::graphql::id` is
/// in C++).
pub struct Id<'a, T: ?Sized>(pub &'a T);

impl<T: IdValue + ?Sized> Output for Id<'_, T> {
    const FIXED: Option<usize> = None;
    // A string can be empty; an optional of one cannot (its selector byte).
    const CAN_BE_EMPTY: bool = !T::NULLABLE;
    const NULLABLE: bool = T::NULLABLE;
    const WIRE: u64 = fold(T::WIRE, 0x6964);
    const KEY: u64 = join_key(T::KEY, 0x6964);
    fn is_absent(&self) -> bool {
        self.0.id_text().is_none()
    }
    fn type_name() -> Cow<'static, str> {
        Cow::Borrowed("ID")
    }
    fn field_type(registry: &mut Registry) -> PsszResult<FieldType> {
        let leaf = FieldType::Leaf { name: "ID".into(), wire: <String as ToPsszSchema>::schema(&mut registry.ir)? };
        Ok(if T::NULLABLE { FieldType::Option(Box::new(leaf)) } else { leaf })
    }
    fn scan(_cx: &mut Context<'_>, has_set: bool, _b: u32, _e: u32, _d: u32) -> Res<Option<u64>> {
        Ok(leaf_scan::<String>(has_set)?.map(|bound| bound + u64::from(T::NULLABLE)))
    }
    fn emit(&self, cx: &mut Context<'_>, out: &mut Vec<u8>, _b: u32, _e: u32) -> Res<()> {
        let text = self.0.id_text();
        if !T::NULLABLE {
            return match text {
                Some(text) => {
                    out.extend_from_slice(text.as_bytes());
                    Ok(())
                }
                None => cx.rise(String::from("an id that is not null has no value")),
            };
        }
        emit_optional_with(text.is_some(), true, cx, out, |_, out| {
            out.extend_from_slice(text.as_deref().unwrap_or_default().as_bytes());
            Ok(())
        })
    }
}

/// A field marked `#[graphql(id)]`, from a view of its stored value: the
/// value is decoded (an id is not its stored bytes).
pub fn emit_view_id<F: IdValue + PsszPack<Pssz> + PsszUnpack<Pssz>>(
    view: PsszView<'_, F>,
    cx: &mut Context<'_>,
    out: &mut Vec<u8>,
    unit: u16,
    at: &mut u32,
    record: &mut RecordState,
) -> Res<()> {
    let value = crate::pssz::decode_strict::<Pssz, F>(view.bytes()).map_err(|_| STORED_ROW)?;
    emit_member(&Id(&value), cx, out, unit, at, record)
}

// ── Arguments ───────────────────────────────────────────────────────────────

/// A type an argument can have.
pub trait Input: Sized {
    /// The wire type, and whether the argument may be left out or null.
    fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)>;
    /// The wire facts an argument of this type adds to its field's signature.
    const WIRE: u64;
    /// The GraphQL type, without the outer `!`.
    fn gql_type() -> String;
    /// An integer (or an optional one): its size in bytes, and whether it
    /// is signed. An argument named `first` or `last` of such a type is the
    /// field's page size, read at this width.
    const INTEGER: Option<(u8, bool)> = None;
    /// The value when the argument is not given; `None`: it is required.
    fn absent() -> Option<Self> {
        None
    }
    fn read(cx: &Context<'_>, src: u8, small: u8, heap: usize) -> Res<Self>;
}

#[doc(hidden)]
pub fn read_pssz<T: PsszPack<Pssz> + PsszUnpack<Pssz>>(cx: &Context<'_>, src: u8, small: u8, heap: usize) -> Res<T> {
    if src == 0 && T::IS_FIXED_SIZE && T::FIXED_SIZE <= 8 && T::FIXED_SIZE > 0 {
        // A small integer in the unit: the value's little-endian bytes.
        let mut bytes = [0u8; 8];
        bytes[0] = small;
        return crate::pssz::decode_strict::<Pssz, T>(&bytes[..T::FIXED_SIZE])
            .map_err(|_| Invalid("an argument value that is not valid"));
    }
    if src != 1 {
        return Err(Invalid(if src == 2 {
            "null for an argument that is not optional"
        } else {
            "an immediate for an argument that is not an integer"
        }));
    }
    let outside = Invalid("an argument value outside the heap");
    let bytes = if T::IS_FIXED_SIZE {
        cx.value_bytes(heap, T::FIXED_SIZE).ok_or(outside)?
    } else {
        let count = cx.value_bytes(heap, 2).ok_or(outside)?;
        cx.value_bytes(heap + 2, usize::from(u16::from_le_bytes([count[0], count[1]]))).ok_or(outside)?
    };
    // Exactly a value of the type: one with members the type does not
    // have is not passed on with them dropped.
    match crate::pssz::decode_checked::<Pssz, T>(bytes) {
        Ok(decoded) if decoded.has_unknown => Err(UNKNOWN_MEMBERS),
        Ok(decoded) => Ok(decoded.value),
        Err(_) => Err(NOT_VALID),
    }
}

impl<T: Input> Input for Option<T> {
    fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)> {
        Ok((T::arg(registry)?.0, true))
    }
    const WIRE: u64 = fold(T::WIRE, 0x6f70);
    const INTEGER: Option<(u8, bool)> = T::INTEGER;
    fn gql_type() -> String {
        T::gql_type()
    }
    fn absent() -> Option<Self> {
        Some(None)
    }
    fn read(cx: &Context<'_>, src: u8, small: u8, heap: usize) -> Res<Self> {
        if src == 2 {
            return Ok(None);
        }
        T::read(cx, src, small, heap).map(Some)
    }
}

impl<T: Input> Input for Vec<T>
where
    Vec<T>: PsszPack<Pssz> + PsszUnpack<Pssz> + ToPsszSchema,
{
    fn arg(registry: &mut Registry) -> PsszResult<(AnyType, bool)> {
        Ok((<Vec<T> as ToPsszSchema>::schema(&mut registry.ir)?, false))
    }
    const WIRE: u64 = fold(T::WIRE, 0x6c69);
    fn gql_type() -> String {
        format!("[{}!]", T::gql_type())
    }
    fn read(cx: &Context<'_>, src: u8, small: u8, heap: usize) -> Res<Self> {
        if src == 0 {
            return Err(Invalid("an immediate for an argument that is not an integer"));
        }
        read_pssz::<Vec<T>>(cx, src, small, heap)
    }
}

/// The arguments given to one field.
pub struct Args {
    given: u32,
    src: [u8; 32],
    small: [u8; 32],
    /// Where a value is: in the heap, or past it in the request's values.
    heap: [u32; 32],
    /// Why a parameter of this call has no usable value.
    bad: Option<Invalid>,
}

impl Args {
    /// Argument `index`, or its default when it was not given.
    pub fn get<P: Input>(&self, cx: &Context<'_>, index: usize) -> Res<P> {
        if let Some(bad) = self.bad {
            return Err(bad);
        }
        if (self.given >> index) & 1 == 0 {
            return P::absent().ok_or(Invalid("a required argument is missing"));
        }
        P::read(cx, self.src[index], self.small[index], self.heap[index] as usize)
    }
}

/// Reads the selection-set length and the arguments of a field with
/// arguments (emit pass: the units were scanned).
pub fn begin_call(cx: &Context<'_>, unit: u16, at: &mut u32) -> (u32, Args) {
    let length = if unit & SET != 0 {
        *at += 1;
        u32::from(cx.unit(*at - 1))
    } else {
        0
    };
    let mut args = Args { given: 0, src: [0; 32], small: [0; 32], heap: [0; 32], bad: None };
    if unit & ARGS != 0 {
        loop {
            let a = cx.unit(*at);
            *at += 1;
            let param = usize::from((a >> 10) & 31);
            let mut src = (a >> 8) & 3;
            if src == PARAMETER {
                // The argument is what the request gives the parameter: a
                // value read as one in the heap is, null, or not given.
                match cx.parameter(a as u8) {
                    Ok(Given::At(from)) => {
                        src = 1;
                        args.heap[param] = from;
                    }
                    Ok(Given::Null) => src = 2,
                    Ok(Given::Nothing) => src = PARAMETER,
                    Err(bad) => {
                        args.bad.get_or_insert(bad);
                    }
                }
            } else if src == 1 {
                args.heap[param] = u32::from(cx.unit(*at));
                *at += 1;
            }
            if src != PARAMETER {
                args.given |= 1 << param;
                args.src[param] = src as u8;
                args.small[param] = a as u8;
            }
            if a & 0x8000 != 0 {
                break;
            }
        }
    }
    (length, args)
}

/// Scan: reads the arguments of the field whose units begin at `at` as they
/// will be read when the field is run, and keeps none. A request is refused
/// for one that is not a value of its type before anything is run: a
/// mutation is all of its fields or none.
pub fn check_args(cx: &mut Context<'_>, unit: u16, at: u32, read: impl FnOnce(&Context<'_>, &Args) -> Res<()>) {
    if cx.bad_argument.is_some() {
        return;
    }
    let mut at = at;
    let (_, args) = begin_call(cx, unit, &mut at);
    if let Err(bad) = read(cx, &args) {
        cx.bad_argument = Some(bad);
    }
}

/// The schema entry of one argument.
pub fn arg_of<P: Input>(name: &str, registry: &mut Registry) -> PsszResult<Arg> {
    let (ty, optional) = P::arg(registry)?;
    Ok(Arg { name: name.into(), ty, type_name: P::gql_type(), optional, description: None })
}

/// The schema entry of one argument that has a description.
pub fn arg_described<P: Input>(name: &str, description: &str, registry: &mut Registry) -> PsszResult<Arg> {
    let mut arg = arg_of::<P>(name, registry)?;
    arg.description = Some(description.into());
    Ok(arg)
}

/// The refusal of an answer larger than [`Limits::max_response_bytes`].
pub const TOO_LARGE: Invalid = Invalid("the response is larger than this service allows");

/// The refusal of a query compiled against other field definitions.
pub const OTHER_DEFINITIONS: Invalid = Invalid("the query was compiled for other definitions of the fields it uses");

fn run<R: Object>(
    root: &R,
    operation: u8,
    pql: &[u8],
    signature: Option<u64>,
    limits: &Limits,
    out: &mut Vec<u8>,
) -> Res<Vec<FieldError>> {
    let mut cx = Context::open(pql, limits)?;
    if cx.operation != operation {
        return Err(Invalid(if operation == 0 {
            "a mutation was sent where a query is expected"
        } else {
            "a query was sent where a mutation is expected"
        }));
    }
    let end = cx.n_units;
    match (scan_set::<R>(&mut cx, 0, end, 0), signature) {
        (Ok(_), None) => (),
        (Ok(_), Some(expected)) if expected == cx.signature => (),
        (Ok(_), Some(_)) => return Err(OTHER_DEFINITIONS),
        (Err(invalid), None) => return Err(invalid),
        // Not a matter of definitions: a limit, and units no compiler writes
        // whatever it compiled for.
        (Err(invalid), Some(_)) if invalid == TOO_DEEP || invalid == ARGUMENT_ORDER => return Err(invalid),
        // A query that says what it expects and does not fit the fields
        // here (a slot that is gone, a field that became an object) was
        // compiled for other definitions: its signature cannot match.
        (Err(_), Some(_)) => return Err(OTHER_DEFINITIONS),
    }
    // The signature first: a client whose query is for other definitions
    // must learn that before anything else it could be told.
    if limits.max_complexity.is_some_and(|most| cx.cost > most) {
        return Err(TOO_COSTLY);
    }
    if let Some(bad) = cx.bad_argument {
        return Err(bad);
    }
    let start = out.len();
    match emit_set(root, &mut cx, out, 0, end) {
        Ok(()) if out.len() - start > limits.max_response_bytes => {
            out.truncate(start);
            return Err(TOO_LARGE);
        }
        Ok(()) => (),
        // Nothing nullable between the failed field and the root: the whole
        // of `data` is null, which is no data bytes at all.
        Err(RISING) => out.truncate(start),
        Err(invalid) => {
            out.truncate(start);
            return Err(invalid);
        }
    }
    Ok(cx.errors)
}

/// Runs the query `pql` against `root`, appending the PSSZ response to `out`,
/// and returns the field errors in response order. On `Err` the query was
/// malformed or over a limit, and `out` is as it was.
pub fn execute<Q: Object>(root: &Q, pql: &[u8], out: &mut Vec<u8>) -> Res<Vec<FieldError>> {
    run(root, 0, pql, None, &Limits::default(), out)
}

/// [`execute`] under `limits`.
pub fn execute_with<Q: Object>(root: &Q, pql: &[u8], limits: &Limits, out: &mut Vec<u8>) -> Res<Vec<FieldError>> {
    run(root, 0, pql, None, limits, out)
}

/// Runs the mutation `pql` against the mutation root. A mutation's fields
/// run in order, like any selection set here.
pub fn execute_mutation<M: Object>(root: &M, pql: &[u8], limits: &Limits, out: &mut Vec<u8>) -> Res<Vec<FieldError>> {
    run(root, 1, pql, None, limits, out)
}

/// What a service sends back for a query: one buffer holding the data and
/// the field errors, or why the query was refused.
///
/// ```text
/// 0, data length: u32, data (PSSZ), the PSSZ of the field errors
///    (no data bytes: `data` is null)
/// 1, the reason (UTF-8)
/// 2  compiled for other definitions of the fields it uses ([`respond_checked`])
/// ```
/// A client reads it with `Query::response_json`.
pub fn respond<Q: Object>(root: &Q, pql: &[u8], limits: &Limits) -> Vec<u8> {
    envelope(pql, limits, |out| run(root, 0, pql, None, limits, out))
}

/// [`respond`] for a query that says what it expects of the fields it uses
/// (its [signature](fold)): when the service's fields differ, the answer is
/// the single byte 2 and nothing is run.
pub fn respond_checked<Q: Object>(root: &Q, pql: &[u8], signature: u64, limits: &Limits) -> Vec<u8> {
    envelope(pql, limits, |out| run(root, 0, pql, Some(signature), limits, out))
}

/// [`respond_checked`] for a service with a mutation root.
pub fn respond_checked_with_mutation<Q: Object, M: Object>(
    query: &Q,
    mutation: &M,
    pql: &[u8],
    signature: u64,
    limits: &Limits,
) -> Vec<u8> {
    envelope(pql, limits, |out| {
        if pql.get(2) == Some(&1) {
            run(mutation, 1, pql, Some(signature), limits, out)
        } else {
            run(query, 0, pql, Some(signature), limits, out)
        }
    })
}

/// [`respond`] for a service with a mutation root: the query or the mutation
/// is run, by what `pql` says it is.
pub fn respond_with_mutation<Q: Object, M: Object>(query: &Q, mutation: &M, pql: &[u8], limits: &Limits) -> Vec<u8> {
    envelope(pql, limits, |out| {
        if pql.get(2) == Some(&1) {
            run(mutation, 1, pql, None, limits, out)
        } else {
            run(query, 0, pql, None, limits, out)
        }
    })
}

fn envelope(pql: &[u8], limits: &Limits, run: impl FnOnce(&mut Vec<u8>) -> Res<Vec<FieldError>>) -> Vec<u8> {
    let refused = |why: &str| {
        let mut out = vec![1u8];
        out.extend_from_slice(why.as_bytes());
        out
    };
    let mut out = Vec::with_capacity(64 + pql.len());
    out.extend_from_slice(&[0u8; 5]);
    match run(&mut out) {
        Ok(errors) => {
            let data = (out.len() - 5) as u32;
            out[1..5].copy_from_slice(&data.to_le_bytes());
            match crate::pssz::try_encode::<Pssz, Vec<FieldError>>(&errors) {
                Ok(bytes) => out.extend_from_slice(&bytes),
                Err(_) => return refused("the field errors cannot be encoded"),
            }
            // The limit is on the whole answer: the data and the field errors.
            if out.len() - 5 > limits.max_response_bytes {
                return refused(TOO_LARGE.0);
            }
            out
        }
        Err(invalid) if invalid == OTHER_DEFINITIONS => vec![2u8],
        Err(invalid) => refused(invalid.0),
    }
}
