//! The canonical check that does not write.
//!
//! [`check`] walks a frame in place and decides whether it is well formed
//! AND the canonical encoding of its value in the types it is written in
//! (docs/pjson-spec.md §15): the verdict of re-encoding the frame
//! (`pjson_canonical::normalized_of_valid`) and comparing, reached without
//! the encoder. It is what [`crate::pjson::validate`] is.
//!
//! It is written for a small, fixed address space:
//!
//! * **no allocation**: nothing here names `Vec`, `String` or `Box`;
//! * **no encoder, no tables, no formatting**: a number's canonical form is
//!   decided arithmetically. The one place that needs a float's shortest
//!   decimal, or the float nearest a decimal (a generic array of numbers
//!   might have to be a typed `f64` array), does it with a fixed-size
//!   integer on the stack ([`Big`]), not with `core::fmt` or `str::parse`;
//! * **no panics by construction**: every read is a checked one;
//! * **bounded stack**: one small frame per level of nesting (at most 65),
//!   and one leaf of about a kilobyte while a float is being converted.
//!
//! What "canonical" asks beyond "well formed", per construct:
//!
//! | frame | canonical when |
//! |---|---|
//! | integer | the inline form up to 15, else the fewest magnitude bytes |
//! | decimal | not an integer below 2^128; no trailing zero in the mantissa; the fewest mantissa and scale bytes |
//! | float | the notation hint clear; a NaN is the quiet one of its width |
//! | string | raw text (not the escape form) that is UTF-8 |
//! | typed array | not empty |
//! | generic array | empty is `b0 00 00 00`; elements contiguous from 0, the narrowest offset width; not all numbers that a typed array carries (integers of at most 64 bits; or binary64 where that is not larger); not all objects of one shape (that is a row array) |
//! | object | member names UTF-8; entries contiguous from 0; the narrowest offset width; a long key's length in the fewest bytes |
//! | row array | at least one record; names UTF-8 and contiguous; records and fields contiguous from 0; the narrowest widths |

use crate::pjson::{key_hash8, tag, K_MAX_VALIDATION_DEPTH};

/// Why a frame is refused.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum Fault {
    /// Not a frame: a tag, size, count or offset that is not one.
    Malformed = 1,
    /// A frame, and not the canonical encoding of its value.
    NotCanonical = 2,
    /// Containers nested deeper than `K_MAX_VALIDATION_DEPTH`.
    TooDeep = 3,
    /// A string or a member name that is not UTF-8: it has no canonical form.
    NotText = 4,
}

type Check = Result<(), Fault>;
use Fault::{Malformed, NotCanonical, NotText, TooDeep};

/// Whether `bytes` are the canonical frame of a value.
pub fn check(bytes: &[u8]) -> Check {
    value(bytes, 0)
}

// ── Reading ─────────────────────────────────────────────────────────────────

#[inline]
fn byte(v: &[u8], at: usize) -> Result<u8, Fault> {
    v.get(at).copied().ok_or(Malformed)
}

/// `width` little-endian bytes at `at`.
#[inline]
fn uint(v: &[u8], at: usize, width: usize) -> Result<usize, Fault> {
    let bytes = v.get(at..).and_then(|rest| rest.get(..width)).ok_or(Malformed)?;
    Ok(bytes.iter().rev().fold(0usize, |out, b| (out << 8) | *b as usize))
}

#[inline]
fn slice(v: &[u8], from: usize, to: usize) -> Result<&[u8], Fault> {
    v.get(from..to).ok_or(Malformed)
}

/// The count that ends a container.
#[inline]
fn count(v: &[u8]) -> Result<usize, Fault> {
    match v.len().checked_sub(2) {
        Some(at) => uint(v, at, 2),
        None => Err(Malformed),
    }
}

/// The offset-width code of a table that addresses `size` bytes.
#[inline]
fn width_code(size: usize) -> u8 {
    if size <= 0xFF {
        0
    } else if size <= 0xFFFF {
        1
    } else if size <= 0xFF_FFFF {
        2
    } else {
        3
    }
}

/// A 2-bit-prefix varuint: its value, its bytes, and whether those are the
/// fewest that hold the value.
fn varuint(v: &[u8]) -> Result<(u32, usize, bool), Fault> {
    let first = byte(v, 0)?;
    let n = (first >> 6) as usize + 1;
    let mut value = (first & 0x3F) as u32;
    let mut i = 1;
    while i < n {
        value |= (byte(v, i)? as u32) << (6 + 8 * (i - 1));
        i += 1;
    }
    Ok((value, n, n == varuint_bytes(value)))
}

#[inline]
fn varuint_bytes(value: u32) -> usize {
    if value <= 0x3F {
        1
    } else if value <= 0x3FFF {
        2
    } else if value <= 0x3F_FFFF {
        3
    } else {
        4
    }
}

/// Whether `text` is UTF-8, as `core::str::from_utf8` decides it: no
/// overlong form, no surrogate, nothing past U+10FFFF.
fn is_utf8(text: &[u8]) -> bool {
    let mut i = 0;
    while let Some(&lead) = text.get(i) {
        if lead < 0x80 {
            i += 1;
            continue;
        }
        // The bytes that follow, and the range the first of them is in.
        let (more, low, high) = match lead {
            0xC2..=0xDF => (1, 0x80, 0xBF),
            0xE0 => (2, 0xA0, 0xBF),
            0xE1..=0xEC | 0xEE..=0xEF => (2, 0x80, 0xBF),
            0xED => (2, 0x80, 0x9F),
            0xF0 => (3, 0x90, 0xBF),
            0xF1..=0xF3 => (3, 0x80, 0xBF),
            0xF4 => (3, 0x80, 0x8F),
            _ => return false,
        };
        match text.get(i + 1) {
            Some(&next) if next >= low && next <= high => (),
            _ => return false,
        }
        let mut k = 2;
        while k <= more {
            match text.get(i + k) {
                Some(&next) if next & 0xC0 == 0x80 => (),
                _ => return false,
            }
            k += 1;
        }
        i += more + 1;
    }
    true
}

// ── Values ──────────────────────────────────────────────────────────────────

fn is_number(frame: &[u8]) -> bool {
    matches!(frame.first().map(|head| head >> 4), Some(2..=7))
}

fn value(v: &[u8], depth: usize) -> Check {
    if depth > K_MAX_VALIDATION_DEPTH {
        return Err(TooDeep);
    }
    let (&head, rest) = v.split_first().ok_or(Malformed)?;
    let (high, low) = (head >> 4, head & 0x0F);
    let only = |ok: bool| if rest.is_empty() && ok { Ok(()) } else { Err(Malformed) };
    match high {
        tag::NULL => only(low == 0),
        tag::BOOL => only(low <= 1),
        tag::UINT_INLINE => only(true),
        tag::NINT_INLINE => only(low != 0),
        tag::UINT | tag::NEGINT => {
            if rest.len() != low as usize + 1 {
                return Err(Malformed);
            }
            let Some(&top) = rest.last() else { return Err(Malformed) };
            if high == tag::NEGINT && rest.iter().all(|b| *b == 0) {
                return Err(Malformed); // negative zero is reserved
            }
            // The fewest bytes, and not what the inline form holds.
            if top == 0 || (rest.len() == 1 && top <= 15) {
                return Err(NotCanonical);
            }
            Ok(())
        }
        tag::DECIMAL => decimal(rest, low as usize + 1),
        tag::IEEE_FLOAT => {
            let width = low & 0x07;
            if !(1..=3).contains(&width) || rest.len() != 1 << width {
                return Err(Malformed);
            }
            if low & 0x08 != 0 {
                return Err(NotCanonical); // the notation hint
            }
            let bits = uint64(rest);
            let (exponent, fraction, quiet) = match width {
                3 => (0x7FF0_0000_0000_0000u64, 0x000F_FFFF_FFFF_FFFFu64, 0x7FF8_0000_0000_0000u64),
                2 => (0x7F80_0000, 0x007F_FFFF, 0x7FC0_0000),
                _ => (0x7C00, 0x03FF, 0x7E00),
            };
            if bits & exponent == exponent && bits & fraction != 0 && bits != quiet {
                return Err(NotCanonical);
            }
            Ok(())
        }
        tag::STRING => match low {
            0 if is_utf8(rest) => Ok(()),
            0 => Err(NotText),
            // The escape form is text written another way, or not text.
            1 => Err(NotCanonical),
            _ => Err(Malformed),
        },
        tag::BYTES => {
            if low != 0 {
                return Err(Malformed);
            }
            Ok(())
        }
        tag::ARRAY => match low {
            0 => array(v, depth),
            1..=10 => {
                let width = match low - 1 {
                    0 | 4 => 1,
                    1 | 5 => 2,
                    2 | 6 | 8 => 4,
                    _ => 8,
                };
                let n = count(v)?;
                if v.len() < 3 || 1 + n * width + 2 != v.len() {
                    return Err(Malformed);
                }
                // An array with no elements has no element type.
                if n == 0 {
                    return Err(NotCanonical);
                }
                Ok(())
            }
            _ => Err(Malformed),
        },
        tag::OBJECT => match low {
            0 => object(v, depth),
            1 => row_array(v, depth),
            _ => Err(Malformed),
        },
        _ => Err(Malformed),
    }
}

/// Up to eight little-endian bytes.
#[inline]
fn uint64(bytes: &[u8]) -> u64 {
    bytes.iter().take(8).rev().fold(0u64, |out, b| (out << 8) | *b as u64)
}

/// The magnitude of a zigzag mantissa of at most 16 bytes, as four 32-bit
/// limbs: `zz / 2` when even, `(zz + 1) / 2` when odd (a negative one).
fn mantissa_magnitude(zigzag: &[u8]) -> ([u32; 4], bool) {
    let (low, high) = (uint64(zigzag), uint64(zigzag.get(8..).unwrap_or(&[])));
    let negative = low & 1 != 0;
    // (zz + 1) / 2 = zz / 2 + 1 for an odd zz, and never overflows 128 bits.
    let mut limbs = [(low >> 1) as u32, (low >> 33) as u32 | ((high & 1) as u32) << 31, (high >> 1) as u32, (high >> 33) as u32];
    if negative {
        add_small(&mut limbs, 1);
    }
    (limbs, negative)
}

fn decimal(rest: &[u8], bc: usize) -> Check {
    let zigzag = rest.get(..bc).ok_or(Malformed)?;
    let (scale_zigzag, scale_bytes, fewest) = varuint(rest.get(bc..).ok_or(Malformed)?)?;
    if bc + scale_bytes != rest.len() {
        return Err(Malformed);
    }
    let scale = ((scale_zigzag >> 1) as i32) ^ -((scale_zigzag & 1) as i32);
    // The fewest mantissa bytes (zero is an integer), the fewest scale bytes.
    if zigzag.last() == Some(&0) || !fewest {
        return Err(NotCanonical);
    }
    let (mut magnitude, _) = mantissa_magnitude(zigzag);
    // No trailing zero: 2^32 is 6 modulo 10.
    let last_digit = magnitude.iter().rev().fold(0u32, |r, limb| (r * 6 + limb % 10) % 10);
    if last_digit == 0 {
        return Err(NotCanonical);
    }
    // Not an integer below 2^128: those have the integer forms.
    if scale >= 0 {
        if scale > 38 {
            return Ok(());
        }
        let mut i = 0;
        while i < scale {
            if mul_small(&mut magnitude, 10) != 0 {
                return Ok(());
            }
            i += 1;
        }
        return Err(NotCanonical);
    }
    Ok(())
}

// ── Containers ──────────────────────────────────────────────────────────────

/// A generic array: `b0`, the offset-width code, the elements, their
/// offsets, the count.
fn array(v: &[u8], depth: usize) -> Check {
    if v.len() < 4 {
        return Err(Malformed);
    }
    let n = count(v)?;
    let width_byte = byte(v, 1)?;
    if width_byte >> 2 != 0 {
        return Err(Malformed);
    }
    let w = width_byte as usize + 1;
    let table = match v.len().checked_sub(2 + w * n) {
        Some(at) if at >= 2 => at,
        _ => return Err(Malformed),
    };
    let data = slice(v, 2, table)?;
    let mut numbers = true;
    let mut next = if n == 0 { 0 } else { uint(v, table, w)? };
    let first = next;
    let mut i = 0;
    while i < n {
        let from = next;
        next = if i + 1 < n { uint(v, table + (i + 1) * w, w)? } else { data.len() };
        if from > next || next > data.len() {
            return Err(Malformed);
        }
        let element = slice(data, from, next)?;
        value(element, depth + 1)?;
        numbers = numbers && is_number(element);
        i += 1;
    }
    if n == 0 {
        // One empty array: no bytes that nothing addresses, the narrowest width.
        return if v.len() == 4 && width_byte == 0 { Ok(()) } else { Err(NotCanonical) };
    }
    if first != 0 || width_byte != width_code(data.len()) {
        return Err(NotCanonical);
    }
    let element = |i: usize| -> &[u8] {
        let from = uint(v, table + i * w, w).unwrap_or(0);
        let to = if i + 1 < n { uint(v, table + (i + 1) * w, w).unwrap_or(0) } else { data.len() };
        data.get(from..to).unwrap_or(&[])
    };
    if numbers {
        if numbers_are_a_typed_array(n, &element) {
            return Err(NotCanonical);
        }
        return Ok(());
    }
    // Objects that all have the same names, each short: a row array.
    let head = element(0);
    if head.first() != Some(&(tag::OBJECT << 4)) {
        return Ok(());
    }
    let names = count(head)?;
    let mut j = 0;
    while j < names {
        if object_key(head, names, j).len() >= 0xFF {
            return Ok(());
        }
        j += 1;
    }
    if names == 0 {
        return Ok(());
    }
    let mut i = 1;
    while i < n {
        let other = element(i);
        if other.first() != Some(&(tag::OBJECT << 4)) || count(other)? != names {
            return Ok(());
        }
        let mut j = 0;
        while j < names {
            if object_key(other, names, j) != object_key(head, names, j) {
                return Ok(());
            }
            j += 1;
        }
        i += 1;
    }
    Err(NotCanonical)
}

/// Member name `j` of a single object that was checked, with `n` members.
fn object_key(v: &[u8], n: usize, j: usize) -> &[u8] {
    let w = (v.get(1).copied().unwrap_or(0) & 3) as usize + 1;
    let stride = w + 1;
    let Some(table) = v.len().checked_sub(2 + stride * n) else { return &[] };
    let slot = table + j * stride;
    let (Ok(from), Ok(size)) = (uint(v, slot, w), byte(v, slot + w)) else { return &[] };
    let entry = v.get(2 + from..).unwrap_or(&[]);
    if size != 0xFF {
        return entry.get(..size as usize).unwrap_or(&[]);
    }
    match varuint(entry) {
        Ok((excess, bytes, _)) => entry.get(bytes..bytes + 0xFF + excess as usize).unwrap_or(&[]),
        Err(_) => &[],
    }
}

/// A single object: `c0`, the offset-width code, the entries (a name, its
/// value), a hash byte per entry, an offset and a name size per entry, the
/// count.
fn object(v: &[u8], depth: usize) -> Check {
    if v.len() < 4 {
        return Err(Malformed);
    }
    let n = count(v)?;
    let width_byte = byte(v, 1)?;
    if width_byte >> 2 != 0 {
        return Err(Malformed);
    }
    let w = width_byte as usize + 1;
    let stride = w + 1;
    let table = match v.len().checked_sub(2 + stride * n) {
        Some(at) if at >= 2 + n => at,
        _ => return Err(Malformed),
    };
    let hashes = table - n;
    let data = slice(v, 2, hashes)?;
    let mut canonical = true;
    let mut text = true;
    let mut next = if n == 0 { 0 } else { uint(v, table, w)? };
    canonical &= next == 0;
    let mut i = 0;
    while i < n {
        let slot = table + i * stride;
        let from = next;
        let key_size = byte(v, slot + w)?;
        next = if i + 1 < n { uint(v, slot + stride, w)? } else { data.len() };
        if from > next || next > data.len() {
            return Err(Malformed);
        }
        let entry = slice(data, from, next)?;
        let (key_len, prefix) = if key_size != 0xFF {
            (key_size as usize, 0)
        } else {
            let (excess, bytes, fewest) = varuint(entry)?;
            canonical &= fewest;
            (0xFF + excess as usize, bytes)
        };
        let key_end = prefix.checked_add(key_len).filter(|end| *end <= entry.len()).ok_or(Malformed)?;
        let key = slice(entry, prefix, key_end)?;
        if byte(v, hashes + i)? != key_hash8(key) {
            return Err(Malformed);
        }
        value(entry.get(key_end..).ok_or(Malformed)?, depth + 1)?;
        text &= is_utf8(key);
        i += 1;
    }
    if !text {
        return Err(NotText);
    }
    // (With no entries: no bytes that nothing addresses.)
    if !canonical || width_byte != width_code(data.len()) || (n == 0 && !data.is_empty()) {
        return Err(NotCanonical);
    }
    Ok(())
}

/// A row array: `c1`, the two width codes, the names (how many; an offset
/// and a size each; a hash byte each; their bytes), the records (each its
/// field values, then their offsets), the records' offsets, the count.
fn row_array(v: &[u8], depth: usize) -> Check {
    if v.len() < 5 {
        return Err(Malformed);
    }
    let width_byte = byte(v, 1)?;
    if width_byte >> 4 != 0 {
        return Err(Malformed);
    }
    let (slot_code, record_code) = (width_byte & 3, (width_byte >> 2) & 3);
    let (sw, rw) = (slot_code as usize + 1, record_code as usize + 1);
    let n = count(v)?;
    let (k, k_bytes, fewest) = varuint(v.get(2..).ok_or(Malformed)?)?;
    let k = k as usize;
    let mut canonical = fewest;
    let key_slots = 2 + k_bytes;
    // (`k` is bounded first: five bytes a name, in a frame of this size.)
    if k == 0 || k > v.len() || key_slots + 5 * k > v.len() {
        return Err(Malformed);
    }
    let hashes = key_slots + 4 * k;
    let keys = hashes + k;
    let key_slot = |j: usize| -> Result<(usize, usize), Fault> {
        let raw = uint(v, key_slots + 4 * j, 4)?;
        if raw >> 24 == 0xFF {
            return Err(Malformed); // a long name in the shared names
        }
        Ok((raw & 0x00FF_FFFF, raw >> 24))
    };
    // The names take what the last one ends at.
    let mut j = 0;
    let mut keys_size = 0;
    while j < k {
        let (from, size) = key_slot(j)?;
        keys_size = from + size;
        j += 1;
    }
    let body_start = keys + keys_size;
    if body_start + 2 > v.len() {
        return Err(Malformed);
    }
    let mut text = true;
    let mut expected = 0;
    let mut j = 0;
    while j < k {
        let (from, size) = key_slot(j)?;
        if from + size > keys_size {
            return Err(Malformed);
        }
        let key = slice(v, keys + from, keys + from + size)?;
        if byte(v, hashes + j)? != key_hash8(key) {
            return Err(Malformed);
        }
        canonical &= from == expected;
        expected += size;
        text &= is_utf8(key);
        j += 1;
    }
    let record_table = match v.len().checked_sub(2 + n * rw) {
        Some(at) if at >= body_start => at,
        _ => return Err(Malformed),
    };
    let body = slice(v, body_start, record_table)?;
    let mut widest = 0u8;
    let mut next = if n == 0 { 0 } else { uint(v, record_table, rw)? };
    canonical &= next == 0;
    let mut i = 0;
    while i < n {
        let from = next;
        next = if i + 1 < n { uint(v, record_table + (i + 1) * rw, rw)? } else { body.len() };
        if from > next || next > body.len() {
            return Err(Malformed);
        }
        let record = slice(body, from, next)?;
        let table = record.len().checked_sub(k * sw).ok_or(Malformed)?;
        let mut field_end = uint(record, table, sw)?;
        canonical &= field_end == 0;
        let mut j = 0;
        while j < k {
            let field = field_end;
            field_end = if j + 1 < k { uint(record, table + (j + 1) * sw, sw)? } else { table };
            if field > field_end || field_end > table {
                return Err(Malformed);
            }
            value(slice(record, field, field_end)?, depth + 1)?;
            j += 1;
        }
        widest = widest.max(width_code(table));
        i += 1;
    }
    if !text {
        return Err(NotText);
    }
    // No records is the empty array; the widths are the narrowest that
    // hold every record's fields, and the records.
    if !canonical || n == 0 || slot_code != widest || record_code != width_code(body.len()) {
        return Err(NotCanonical);
    }
    Ok(())
}

// ── An array of numbers ─────────────────────────────────────────────────────
//
// A generic array whose elements are all numbers is canonical only when no
// typed array carries them (pjson_canonical::push_number_array): not all
// integers of at most 64 bits; and not all numbers binary64 carries where
// the typed array is not larger than the generic one. The elements are
// canonical frames by now.

/// A number as the array rule sees it.
struct Seen {
    /// The integer it is (below 2^128), if it is one.
    integer: Option<(bool, [u32; 4])>,
    /// The bytes of its frame when it has no declared type and binary64
    /// carries it.
    size: usize,
}

fn integer_size(magnitude: &[u32; 4]) -> usize {
    let bits = bit_length(magnitude);
    if bits <= 4 && magnitude[0] <= 15 {
        1
    } else {
        1 + (bits + 7) / 8
    }
}

/// A finite decimal `magnitude * 10^scale` (the magnitude below 2^64 and
/// not a multiple of ten, or zero): the integer it is, or its size.
fn seen_decimal(negative: bool, magnitude: u64, scale: i32) -> Seen {
    let mut limbs = [magnitude as u32, (magnitude >> 32) as u32, 0, 0];
    let mut whole = scale >= 0 && scale <= 38;
    let mut i = 0;
    while whole && i < scale {
        whole = mul_small(&mut limbs, 10) == 0;
        i += 1;
    }
    if whole || magnitude == 0 {
        let zero = limbs == [0; 4];
        return Seen { integer: Some((negative && !zero, limbs)), size: integer_size(&limbs) };
    }
    // 1 + the zigzag mantissa + the scale; binary64 when that is not smaller.
    let zigzag = (magnitude << 1) - negative as u64;
    let mantissa_bytes = ((64 - zigzag.leading_zeros() as usize) + 7) / 8;
    let scale_zigzag = ((scale << 1) ^ (scale >> 31)) as u32;
    Seen { integer: None, size: (1 + mantissa_bytes.max(1) + varuint_bytes(scale_zigzag)).min(9) }
}

/// The bits of a binary64, or of the binary64 a narrower float is (exactly).
fn seen_float(width: u8, bits: u64) -> Seen {
    let special = Seen { integer: None, size: 9 };
    let (negative, decoded) = match width {
        3 => (bits >> 63 != 0, decode(bits & !(1 << 63), 52, 0x7FF, 1075)),
        2 => (bits >> 31 != 0, decode(bits & 0x7FFF_FFFF, 23, 0xFF, 150)),
        // A binary16 is read as the binary32 it is.
        _ => (bits >> 15 != 0, decode(half_as_single(bits as u32 & 0x7FFF) as u64, 23, 0xFF, 150)),
    };
    match decoded {
        Decoded::Special => special,
        Decoded::Zero if negative => special, // -0 is no integer
        Decoded::Zero => seen_decimal(false, 0, 0),
        Decoded::Finite(float) => {
            let (magnitude, scale) = shortest(&float);
            seen_decimal(negative, magnitude, scale)
        }
    }
}

fn seen(frame: &[u8]) -> Seen {
    let head = frame.first().copied().unwrap_or(0);
    let rest = frame.get(1..).unwrap_or(&[]);
    let small = |negative: bool| Seen { integer: Some((negative, [(head & 0x0F) as u32, 0, 0, 0])), size: 1 };
    match head >> 4 {
        tag::UINT_INLINE => small(false),
        tag::NINT_INLINE => small(true),
        tag::UINT | tag::NEGINT => {
            let (low, high) = (uint64(rest), uint64(rest.get(8..).unwrap_or(&[])));
            let limbs = [low as u32, (low >> 32) as u32, high as u32, (high >> 32) as u32];
            Seen { integer: Some((head >> 4 == tag::NEGINT, limbs)), size: frame.len() }
        }
        // A canonical decimal is no integer; its frame is its size.
        tag::DECIMAL => Seen { integer: None, size: frame.len().min(9) },
        _ => seen_float(head & 0x07, uint64(rest)),
    }
}

fn numbers_are_a_typed_array<'a>(n: usize, element: &dyn Fn(usize) -> &'a [u8]) -> bool {
    // Integers of at most 64 bits, that one element code holds.
    let (mut integers, mut any_negative, mut most) = (true, false, 0u64);
    let mut sizes = 0usize;
    let mut i = 0;
    while i < n {
        let number = seen(element(i));
        sizes += number.size;
        match number.integer {
            Some((negative, limbs)) if limbs[2] == 0 && limbs[3] == 0 => {
                let magnitude = limbs[0] as u64 | (limbs[1] as u64) << 32;
                if negative {
                    any_negative = true;
                    integers &= magnitude <= 1 << 63;
                } else {
                    most = most.max(magnitude);
                }
            }
            _ => integers = false,
        }
        i += 1;
    }
    if integers && (!any_negative || most <= i64::MAX as u64) {
        return true;
    }
    // Binary64, when the typed array is not larger than the generic one...
    let generic = 2 + sizes + n * (width_code(sizes) as usize + 1) + 2;
    if 1 + n * 8 + 2 > generic {
        return false;
    }
    // ... and binary64 carries every element: a float is one; an integer
    // or a decimal when the float nearest it reads back as exactly it.
    let mut i = 0;
    while i < n {
        if !carried(element(i)) {
            return false;
        }
        i += 1;
    }
    true
}

/// Whether binary64 carries the number of a canonical frame.
fn carried(frame: &[u8]) -> bool {
    let head = frame.first().copied().unwrap_or(0);
    let rest = frame.get(1..).unwrap_or(&[]);
    let (mut limbs, mut scale) = match head >> 4 {
        tag::UINT_INLINE | tag::NINT_INLINE => return true, // sixteen digits at most
        tag::UINT | tag::NEGINT => {
            let (low, high) = (uint64(rest), uint64(rest.get(8..).unwrap_or(&[])));
            ([low as u32, (low >> 32) as u32, high as u32, (high >> 32) as u32], 0i32)
        }
        tag::DECIMAL => {
            let bc = (head & 0x0F) as usize + 1;
            let Ok((scale_zigzag, _, _)) = varuint(rest.get(bc..).unwrap_or(&[])) else { return false };
            let (limbs, _) = mantissa_magnitude(rest.get(..bc).unwrap_or(&[]));
            (limbs, ((scale_zigzag >> 1) as i32) ^ -((scale_zigzag & 1) as i32))
        }
        _ => return true,
    };
    if limbs == [0; 4] {
        return true;
    }
    // In normal form: no trailing zeros.
    loop {
        let mut shorter = limbs;
        if div_ten(&mut shorter) != 0 {
            break;
        }
        limbs = shorter;
        scale += 1;
    }
    // More than seventeen digits: no float reads back as them.
    if limbs[2] != 0 || limbs[3] != 0 {
        return false;
    }
    let magnitude = limbs[0] as u64 | (limbs[1] as u64) << 32;
    if magnitude >= 100_000_000_000_000_000 {
        return false;
    }
    match nearest(magnitude, scale) {
        Some(bits) => match decode(bits, 52, 0x7FF, 1075) {
            Decoded::Finite(float) => shortest(&float) == (magnitude, scale),
            _ => false,
        },
        None => false,
    }
}

// ── Floats, arithmetically ──────────────────────────────────────────────────

/// A finite, non-zero float: `mantissa * 2^exponent`, as the standard
/// library's `integer_decode` has it.
struct Float {
    mantissa: u64,
    exponent: i32,
    /// The least mantissa of a normal: the float below is half as far.
    least: bool,
    subnormal: bool,
}

enum Decoded {
    Zero,
    /// A NaN or an infinity.
    Special,
    Finite(Float),
}

/// Decodes the magnitude bits of a float with `fraction_bits` of fraction.
fn decode(bits: u64, fraction_bits: u32, exponent_mask: u64, bias: i32) -> Decoded {
    let fraction = bits & ((1 << fraction_bits) - 1);
    let exponent = (bits >> fraction_bits) & exponent_mask;
    if exponent == exponent_mask {
        return Decoded::Special;
    }
    if exponent == 0 {
        if fraction == 0 {
            return Decoded::Zero;
        }
        return Decoded::Finite(Float { mantissa: fraction << 1, exponent: -bias, least: false, subnormal: true });
    }
    Decoded::Finite(Float {
        mantissa: fraction | 1 << fraction_bits,
        exponent: exponent as i32 - bias,
        least: fraction == 0,
        subnormal: false,
    })
}

/// The binary32 a binary16 (its magnitude bits) is.
fn half_as_single(bits: u32) -> u32 {
    let (exponent, fraction) = (bits >> 10, bits & 0x3FF);
    if exponent == 0x1F {
        return 0x7F80_0000 | fraction << 13;
    }
    if exponent != 0 {
        return (exponent + 112) << 23 | fraction << 13;
    }
    if fraction == 0 {
        return 0;
    }
    // A subnormal half is a normal single.
    let shift = fraction.leading_zeros() - 21;
    (113 - shift) << 23 | ((fraction << shift) & 0x3FF) << 13
}

/// An unsigned integer of 1280 bits, on the stack: enough for the largest
/// and the smallest binary64 against a power of ten.
const LIMBS: usize = 40;
type Big = [u32; LIMBS];

fn big(value: u64) -> Big {
    let mut out = [0u32; LIMBS];
    out[0] = value as u32;
    out[1] = (value >> 32) as u32;
    out
}

/// `x *= m`; what does not fit is returned.
fn mul_small(x: &mut [u32], m: u32) -> u32 {
    let mut carry = 0u64;
    for limb in x.iter_mut() {
        let wide = *limb as u64 * m as u64 + carry;
        *limb = wide as u32;
        carry = wide >> 32;
    }
    carry as u32
}

/// `x /= 10`; the remainder is returned.
fn div_ten(x: &mut [u32]) -> u32 {
    let mut rem = 0u64;
    for limb in x.iter_mut().rev() {
        let wide = rem << 32 | *limb as u64;
        *limb = (wide / 10) as u32;
        rem = wide % 10;
    }
    rem as u32
}

fn add_small(x: &mut [u32], mut carry: u32) {
    for limb in x.iter_mut() {
        let (sum, over) = limb.overflowing_add(carry);
        *limb = sum;
        carry = over as u32;
        if carry == 0 {
            break;
        }
    }
}

fn add(x: &mut Big, y: &Big) {
    let mut carry = 0u64;
    for (a, b) in x.iter_mut().zip(y) {
        let sum = *a as u64 + *b as u64 + carry;
        *a = sum as u32;
        carry = sum >> 32;
    }
}

/// `x -= y`, for `x >= y`.
fn sub(x: &mut Big, y: &Big) {
    let mut borrow = 0u64;
    for (a, b) in x.iter_mut().zip(y) {
        let difference = (*a as u64).wrapping_sub(*b as u64).wrapping_sub(borrow);
        *a = difference as u32;
        borrow = (difference >> 32) & 1;
    }
}

fn compare(x: &Big, y: &Big) -> core::cmp::Ordering {
    for (a, b) in x.iter().zip(y).rev() {
        if a != b {
            return a.cmp(b);
        }
    }
    core::cmp::Ordering::Equal
}

/// `x <<= bits`, for a result that fits.
fn shift(x: &mut Big, bits: u32) {
    let (limbs, bits) = ((bits / 32) as usize, bits % 32);
    let limb = |x: &Big, at: usize| x.get(at).copied().unwrap_or(0);
    let mut i = LIMBS;
    while i > 0 {
        i -= 1;
        // (An index below zero wraps past the end: no limb, zero.)
        let high = limb(x, i.wrapping_sub(limbs));
        let low = if bits != 0 { limb(x, i.wrapping_sub(limbs + 1)) >> (32 - bits) } else { 0 };
        if let Some(slot) = x.get_mut(i) {
            *slot = high << bits | low;
        }
    }
}

fn bit_length(x: &[u32]) -> usize {
    for (i, limb) in x.iter().enumerate().rev() {
        if *limb != 0 {
            return 32 * i + 32 - limb.leading_zeros() as usize;
        }
    }
    0
}

/// The shortest decimal that reads back to a float, as `magnitude *
/// 10^scale` with no trailing zero: the fewest digits inside the float's
/// rounding interval and, among those, the nearest. This is the free-format
/// algorithm of Steele and White as the standard library's `{:e}` runs it
/// (`core::num::flt2dec::strategy::dragon::format_shortest`), so the digits
/// are the same.
fn shortest(float: &Float) -> (u64, i32) {
    // The float and the half-distances to its neighbours, over one power
    // of two; the bounds are inside the interval when the mantissa is even.
    let (mantissa, below, above, exponent) = if float.subnormal {
        (float.mantissa, 1, 1, float.exponent)
    } else if float.least {
        (float.mantissa << 2, 1, 2, float.exponent - 2)
    } else {
        (float.mantissa << 1, 1, 1, float.exponent - 1)
    };
    let inclusive = float.mantissa & 1 == 0;
    let within = |order: core::cmp::Ordering| {
        order == core::cmp::Ordering::Less || (inclusive && order == core::cmp::Ordering::Equal)
    };
    // An estimate of the decimal exponent, at most one too small.
    let bits = 64 - (mantissa + above - 1).leading_zeros() as i64;
    let mut k = (((bits + exponent as i64) * 1_292_913_986) >> 32) as i32;
    let (mut value, mut minus, mut plus, mut scale) = (big(mantissa), big(below), big(above), big(1));
    if exponent < 0 {
        shift(&mut scale, (-exponent) as u32);
    } else {
        shift(&mut value, exponent as u32);
        shift(&mut minus, exponent as u32);
        shift(&mut plus, exponent as u32);
    }
    let mut i = 0;
    while i < k {
        mul_small(&mut scale, 10);
        i += 1;
    }
    while i > k {
        mul_small(&mut value, 10);
        mul_small(&mut minus, 10);
        mul_small(&mut plus, 10);
        i -= 1;
    }
    // Whether `scale` is inside `value + plus`.
    let reaches = |value: &mut Big, plus: &Big, scale: &Big| {
        add(value, plus);
        let order = compare(scale, value);
        sub(value, plus);
        order
    };
    if within(reaches(&mut value, &plus, &scale)) {
        k += 1;
    } else {
        mul_small(&mut value, 10);
        mul_small(&mut minus, 10);
        mul_small(&mut plus, 10);
    }
    let mut magnitude = 0u64;
    let mut digits = 0;
    let (down, up) = loop {
        let mut digit = 0;
        while compare(&value, &scale) != core::cmp::Ordering::Less {
            sub(&mut value, &scale);
            digit += 1;
        }
        magnitude = magnitude * 10 + digit;
        digits += 1;
        let down = within(compare(&value, &minus));
        let up = within(reaches(&mut value, &plus, &scale));
        if down || up || digits == 19 {
            break (down, up);
        }
        mul_small(&mut value, 10);
        mul_small(&mut minus, 10);
        mul_small(&mut plus, 10);
    };
    // Up when only up is inside, or both are and what is left is half or more.
    if up && (!down || {
        mul_small(&mut value, 2);
        compare(&value, &scale) != core::cmp::Ordering::Less
    }) {
        magnitude += 1;
    }
    let mut scale = k - digits;
    while magnitude != 0 && magnitude % 10 == 0 {
        magnitude /= 10;
        scale += 1;
    }
    (magnitude, scale)
}

/// The bits of the binary64 nearest `magnitude * 10^scale` (ties to even),
/// for a magnitude below 10^17 that is not zero; `None` when that is zero
/// or an infinity.
fn nearest(magnitude: u64, scale: i32) -> Option<u64> {
    let mut digits = 0;
    let mut rest = magnitude;
    while rest != 0 {
        rest /= 10;
        digits += 1;
    }
    // Below half the least float, or above the greatest.
    if digits + scale > 310 || digits + scale < -324 {
        return None;
    }
    let (mut top, mut bottom) = (big(magnitude), big(1));
    let mut i = 0;
    while i < scale {
        mul_small(&mut top, 10);
        i += 1;
    }
    while i > scale {
        mul_small(&mut bottom, 10);
        i -= 1;
    }
    // `top * 2^t / bottom` in [2^52, 2^53), or below it at the least exponent.
    let mut t = 52 - (bit_length(&top) as i32 - bit_length(&bottom) as i32);
    let capped = t >= 1074;
    if capped {
        t = 1074;
    }
    if t >= 0 {
        shift(&mut top, t as u32);
    } else {
        shift(&mut bottom, (-t) as u32);
    }
    shift(&mut bottom, 52);
    if !capped && compare(&top, &bottom) == core::cmp::Ordering::Less {
        mul_small(&mut top, 2);
        t += 1;
    }
    let mut quotient = 0u64;
    let mut bit = 0;
    loop {
        quotient <<= 1;
        if compare(&top, &bottom) != core::cmp::Ordering::Less {
            sub(&mut top, &bottom);
            quotient |= 1;
        }
        mul_small(&mut top, 2);
        bit += 1;
        if bit == 53 {
            break;
        }
    }
    // `top` is twice what is left: against `bottom`, which half it is in.
    match compare(&top, &bottom) {
        core::cmp::Ordering::Greater => quotient += 1,
        core::cmp::Ordering::Equal => quotient += quotient & 1,
        core::cmp::Ordering::Less => (),
    }
    if quotient == 0 {
        return None;
    }
    if quotient == 1 << 53 {
        quotient = 1 << 52;
        t -= 1;
    }
    if quotient < 1 << 52 {
        return Some(quotient); // a subnormal: t is 1074
    }
    let exponent = 1075 - t;
    if exponent > 2046 {
        return None;
    }
    Some((exponent as u64) << 52 | (quotient - (1 << 52)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::pjson_canonical::{carried_by_f64, f32_reads_as, f64_reads_as, Decimal, Number};

    fn next(seed: &mut u64) -> u64 {
        *seed ^= *seed << 13;
        *seed ^= *seed >> 7;
        *seed ^= *seed << 17;
        *seed
    }

    fn shortest_of(bits: u64) -> Option<(u64, i32)> {
        match decode(bits & !(1 << 63), 52, 0x7FF, 1075) {
            Decoded::Finite(float) => Some(shortest(&float)),
            _ => None,
        }
    }

    #[test]
    fn utf8_is_decided_as_the_standard_library_decides_it() {
        let mut seed = 0x1234_5678_9abc_def1u64;
        let interesting = [0x00, 0x7F, 0x80, 0xBF, 0xC0, 0xC1, 0xC2, 0xDF, 0xE0, 0xED, 0xEF, 0xF0, 0xF4, 0xF5, 0xFF, 0x9F, 0xA0, 0x8F, 0x90];
        for _ in 0..400_000 {
            let len = (next(&mut seed) % 7) as usize;
            let text: Vec<u8> = (0..len).map(|_| interesting[(next(&mut seed) % interesting.len() as u64) as usize]).collect();
            assert_eq!(is_utf8(&text), core::str::from_utf8(&text).is_ok(), "{text:02x?}");
        }
        for text in ["", "a", "né", "☃", "😀", "\u{10FFFF}", "\u{FEFF}x"] {
            assert!(is_utf8(text.as_bytes()));
        }
    }

    #[test]
    fn a_float_has_the_shortest_decimal_the_standard_library_writes() {
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        let check = |bits: u64| {
            let f = f64::from_bits(bits & !(1 << 63));
            if !f.is_finite() || f == 0.0 {
                return;
            }
            let Number::Finite(expected) = f64_reads_as(f) else { unreachable!() };
            assert_eq!(shortest_of(bits), Some((expected.mag as u64, expected.scale)), "{f:e} ({bits:016x})");
        };
        for bits in [1u64, 2, 0x000F_FFFF_FFFF_FFFF, 0x0010_0000_0000_0000, 0x0010_0000_0000_0001, 0x7FEF_FFFF_FFFF_FFFF, 0x3FF0_0000_0000_0000, 0x4340_0000_0000_0000, 0x4330_0000_0000_0000, 0x433F_FFFF_FFFF_FFFF] {
            check(bits);
        }
        for exponent in 0..2047u64 {
            check(exponent << 52);
            check(exponent << 52 | 1);
            check(exponent << 52 | 0x000F_FFFF_FFFF_FFFF);
        }
        for _ in 0..60_000 {
            check(next(&mut seed));
        }
        for text in ["0.1", "0.3", "1e23", "9007199254740993", "5e-324", "1.7976931348623157e308", "123456.789", "2.2250738585072014e-308"] {
            check(text.parse::<f64>().unwrap().to_bits());
        }
        // At the width of a binary32, and of a binary16 read as one.
        let single = |f: f32| {
            if !f.is_finite() || f == 0.0 {
                return;
            }
            let Number::Finite(expected) = f32_reads_as(f.abs()) else { unreachable!() };
            let Decoded::Finite(float) = decode(f.abs().to_bits() as u64, 23, 0xFF, 150) else { unreachable!() };
            assert_eq!(shortest(&float), (expected.mag as u64, expected.scale), "{f:e}");
        };
        for _ in 0..60_000 {
            single(f32::from_bits(next(&mut seed) as u32));
        }
        for bits in [1u32, 0x007F_FFFF, 0x0080_0000, 0x7F7F_FFFF, 0x3DCC_CCCD, 0x4B80_0000] {
            single(f32::from_bits(bits));
        }
        for half in 0..0x7C00u32 {
            let expected = crate::pjson_json::f16_bits_to_f64(half as u16) as f32;
            assert_eq!(half_as_single(half), expected.to_bits(), "{half:04x}");
        }
    }

    #[test]
    fn the_float_nearest_a_decimal_is_the_one_the_standard_library_parses() {
        let mut seed = 0x0123_4567_89ab_cdefu64;
        let check = |magnitude: u64, scale: i32| {
            let parsed = format!("{magnitude}e{scale}").parse::<f64>().unwrap();
            let expected = (parsed.is_finite() && parsed != 0.0).then_some(parsed.to_bits());
            assert_eq!(nearest(magnitude, scale), expected, "{magnitude}e{scale}");
            // And whether binary64 carries it.
            let number = Number::Finite(Decimal { neg: false, mag: magnitude as u128, scale }.normalized());
            let ours = nearest(magnitude, scale).and_then(shortest_of).is_some_and(|(m, s)| {
                let Number::Finite(d) = number else { unreachable!() };
                (m as u128, s) == (d.mag, d.scale)
            });
            assert_eq!(ours, carried_by_f64(&number).is_some(), "{magnitude}e{scale}");
        };
        for (magnitude, scale) in [
            (1, 0), (1, 308), (17976931348623157, 292), (17976931348623158, 292), (17976931348623159, 292), (2, 308),
            (5, -324), (3, -324), (2, -324), (25, -325), (24703282292062327, -340), (24703282292062328, -340),
            (22250738585072014, -324), (22250738585072011, -324), (9007199254740993, 0), (9007199254740992, 0),
            (1, 23), (99999999999999999, 0), (1, -400), (1, 400), (12345678901234567, -10),
        ] {
            check(magnitude, scale);
        }
        for _ in 0..60_000 {
            let magnitude = match next(&mut seed) % 3 {
                0 => next(&mut seed) % 100_000_000_000_000_000,
                1 => next(&mut seed) % 1_000_000,
                _ => 9_007_199_254_740_000 + next(&mut seed) % 2_000,
            }
            .max(1);
            let scale = (next(&mut seed) % 700) as i32 - 350;
            check(magnitude, scale);
        }
    }
}
