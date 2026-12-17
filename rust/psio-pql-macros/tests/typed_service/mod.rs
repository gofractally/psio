//! The service of the typed-read corpus (`conformance/pql/typed.json`): one
//! field for every kind of value a query can select or be given, so that a
//! client in another language can be held to what the Rust client reads
//! from the same bytes. Shared by the test that keeps its published schema
//! file honest and the test that queries it through `pql_query!`.
//!
//! The doc comments here are the schema's descriptions: they are in
//! `typed-schema.graphql`, and the comments of the types a client generates.

#![allow(dead_code)] // (each test that shares this uses a part of it)

use psio::graphql::Connection;
use psio::pssz::{RawString, Uint256};
use psio::{GraphqlObject, GraphqlUnion, JsonText, PsszPack, PsszUnpack, ToPsszSchema};

/// 2^53 + 1: the first integer a JSON number cannot hold.
pub const PAST_DOUBLE: u64 = (1 << 53) + 1;
/// The id of the first row: every cursor is beyond 2^53.
pub const FIRST_ROW: u64 = 1 << 60;
/// How many rows there are.
pub const ROWS: u64 = 5;

/// A colour.
#[derive(Clone, Copy, Debug, PartialEq, JsonText, PsszPack, PsszUnpack, ToPsszSchema)]
#[repr(u8)]
pub enum Color {
    #[psio(name = "RED")]
    Red = 0,
    #[psio(name = "GREEN")]
    Green = 1,
    #[psio(name = "BLUE")]
    Blue = 7,
}
psio::graphql_scalar!(Color);

/// An account: a number on the wire, a name as text.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PsszPack, PsszUnpack, ToPsszSchema)]
#[psio(transparent, custom = "AccountNumber")]
pub struct AccountNumber {
    pub value: u64,
}
psio::graphql_scalar!(AccountNumber);

/// One value of every scalar.
#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Scalars {
    pub u8_value: u8,
    pub u16_value: u16,
    pub u32_value: u32,
    /// 64 bits: a number cannot hold every value of it.
    pub u64_value: u64,
    pub i8_value: i8,
    pub i16_value: i16,
    pub i32_value: i32,
    pub i64_value: i64,
    pub f32_value: f32,
    pub f64_value: f64,
    pub flag: bool,
    pub text: String,
    /// Bytes that need not be text.
    pub raw: RawString,
    pub wide: Uint256,
    /// Bytes, as a list of them.
    pub bytes: Vec<u8>,
    pub color: Color,
    pub account: AccountNumber,
}

/// What `echo` was given.
#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Echo {
    pub id: u64,
    pub signed: i64,
    pub bytes: Vec<u8>,
    pub maybe: Option<u64>,
    pub color: Option<Color>,
    pub words: Vec<String>,
    pub ids: Vec<u64>,
    pub account: AccountNumber,
    pub ratio: f64,
    pub small: i16,
    pub on: bool,
}

/// A record inside a row.
#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Inner {
    pub depth: u8,
    pub weights: Vec<f64>,
    /// Null at the end of a record: a writer leaves it out.
    pub label: Option<String>,
}

/// A row of the table `rows` pages through.
#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Row {
    /// The row's key, and its cursor: beyond 2^53.
    pub id: u64,
    pub name: String,
    pub tags: Vec<String>,
    /// The row's bytes; empty for the first.
    pub payload: Vec<u8>,
    /// Null for every other row.
    pub note: Option<String>,
    pub inner: Inner,
    pub maybe_inner: Option<Inner>,
    pub amounts: Vec<u64>,
    pub maybe_list: Option<Vec<u32>>,
    pub list_of_maybe: Vec<Option<i32>>,
    /// No longer filled in.
    #[graphql(deprecated = "use `name`")]
    pub title: Option<String>,
}

#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Circle {
    pub radius: f64,
}

#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Square {
    pub side: u32,
    pub area: u64,
}

/// A circle or a square.
#[derive(Clone, Debug, PartialEq, GraphqlUnion)]
pub enum Shape {
    Circle(Circle),
    Square(Square),
}

pub fn row(id: u64) -> Row {
    let n = id - FIRST_ROW;
    let inner = |depth: u8| Inner {
        depth,
        weights: (0..n).map(|i| (i as f64) * 0.5 - 1.0).collect(),
        label: (depth % 2 == 1).then(|| format!("inner {depth}")),
    };
    Row {
        id,
        name: format!("row {n} \u{00e9}\u{4e16}\u{1f600}"),
        tags: (0..n % 3).map(|t| format!("t{t}")).collect(),
        payload: (0..n * 3).map(|b| (b * 37 + 200) as u8).collect(),
        note: (n % 2 == 1).then(|| format!("note {n}")),
        inner: inner(n as u8),
        maybe_inner: (n % 2 == 0).then(|| inner(n as u8 + 1)),
        amounts: (0..n).map(|i| u64::MAX - i).collect(),
        maybe_list: (n % 3 != 0).then(|| (0..n as u32).collect()),
        list_of_maybe: (0..n as i32).map(|i| (i % 2 == 0).then_some(-i)).collect(),
        title: None,
    }
}

pub struct Query;

#[psio::graphql_object]
impl Query {
    /// One value of every scalar.
    ///
    /// - `which`: 0 the largest of each, 1 the smallest, anything else
    ///   zero and empty.
    pub fn scalars(&self, which: u8) -> Scalars {
        match which {
            0 => Scalars {
                u8_value: u8::MAX,
                u16_value: u16::MAX,
                u32_value: u32::MAX,
                u64_value: u64::MAX,
                i8_value: i8::MAX,
                i16_value: i16::MAX,
                i32_value: i32::MAX,
                i64_value: i64::MAX,
                f32_value: f32::MAX,
                f64_value: f64::MAX,
                flag: true,
                text: "text \"quoted\" \u{00e9}\u{4e16}\u{1f600}\n".into(),
                raw: RawString(vec![0xff, 0x00, 0xc3, 0x28]),
                wide: Uint256 { limb: [u64::MAX, 1, 2, u64::MAX] },
                bytes: (0..=255).collect(),
                color: Color::Blue,
                account: AccountNumber { value: u64::MAX - 1 },
            },
            1 => Scalars {
                u8_value: 0,
                u16_value: 0,
                u32_value: 0,
                u64_value: PAST_DOUBLE,
                i8_value: i8::MIN,
                i16_value: i16::MIN,
                i32_value: i32::MIN,
                i64_value: i64::MIN,
                f32_value: f32::MIN_POSITIVE,
                f64_value: -0.0,
                flag: false,
                text: String::new(),
                raw: RawString(Vec::new()),
                wide: Uint256 { limb: [0, 0, 0, 1] },
                bytes: vec![0],
                color: Color::Red,
                account: AccountNumber { value: PAST_DOUBLE },
            },
            _ => Scalars {
                u8_value: 1,
                u16_value: 258,
                u32_value: 0x0102_0304,
                u64_value: (1 << 53) - 1,
                i8_value: -1,
                i16_value: -2,
                i32_value: -3,
                i64_value: -PAST_DOUBLE.cast_signed(),
                f32_value: 0.1,
                f64_value: 0.1,
                flag: false,
                text: "a".into(),
                raw: RawString(b"raw".to_vec()),
                wide: Uint256::ZERO,
                bytes: Vec::new(),
                color: Color::Green,
                account: AccountNumber { value: 7 },
            },
        }
    }

    /// What it was given, as it was given.
    #[allow(clippy::too_many_arguments)]
    pub fn echo(
        &self,
        id: u64,
        signed: i64,
        bytes: Vec<u8>,
        maybe: Option<u64>,
        color: Option<Color>,
        words: Vec<String>,
        ids: Vec<u64>,
        account: AccountNumber,
        ratio: f64,
        small: i16,
        on: bool,
    ) -> Echo {
        Echo { id, signed, bytes, maybe, color, words, ids, account, ratio, small, on }
    }

    /// The table, by pages. The cursor of a row is its id: a number, not
    /// text.
    ///
    /// - `first`: how many rows (2 unless said).
    /// - `after`: the cursor of the row before the first one wanted.
    pub fn rows(&self, first: Option<i32>, after: Option<u64>) -> Connection<Row, u64> {
        let start = after.map_or(FIRST_ROW, |cursor| cursor.saturating_add(1)).max(FIRST_ROW);
        let end = start.saturating_add(first.unwrap_or(2).clamp(0, 10) as u64).min(FIRST_ROW + ROWS);
        Connection::new((start..end.max(start)).map(|id| (id, row(id))), start > FIRST_ROW, end < FIRST_ROW + ROWS)
    }

    /// One row; null when there is none with that id.
    pub fn row(&self, id: u64) -> Option<Row> {
        (FIRST_ROW..FIRST_ROW + ROWS).contains(&id).then(|| row(id))
    }

    /// A circle, a square, a circle.
    pub fn shapes(&self) -> Vec<Shape> {
        vec![
            Shape::Circle(Circle { radius: 1.5 }),
            Shape::Square(Square { side: 4, area: u64::MAX }),
            Shape::Circle(Circle { radius: 0.0 }),
        ]
    }

    /// A field that can fail, and is null when it does: every other field
    /// of the query is still answered.
    pub fn fragile(&self, fail: bool) -> Result<u32, String> {
        if fail {
            Err("it failed".into())
        } else {
            Ok(7)
        }
    }

    /// Rows of which some fail: each is null where it failed.
    pub fn some_fail(&self) -> Vec<Result<Inner, String>> {
        vec![
            Ok(Inner { depth: 1, weights: vec![1.0], label: None }),
            Err("the second failed".into()),
            Ok(Inner { depth: 3, weights: Vec::new(), label: Some("third".into()) }),
        ]
    }

    /// A number that cannot be null and, when asked, is not a number: the
    /// field fails with nothing nullable above it.
    pub fn strict(&self, fail: bool) -> f64 {
        if fail {
            f64::NAN
        } else {
            0.25
        }
    }
}

/// The schema file a client compiles its queries against.
pub const SCHEMA_FILE: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/typed-schema.bin");
/// The service's SDL, with its descriptions.
pub const SDL_FILE: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/typed-schema.graphql");
