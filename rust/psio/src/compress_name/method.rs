//! Method numbers: 63 bits of arithmetic coding, or a tagged SeaHash.
//! Independent of the identifier tables in `super::tables`.

use super::method_model::{DICTIONARY, MODEL, OFFSETS};

const HASH_BIT: u64 = 1 << 63;
const MAX_LEN: usize = 256;
const QUARTER: u32 = 1 << 30;
const HALF: u32 = 1 << 31;
const ALPHABET: &[u8; 38] = b"\0abcdefghijklmnopqrstuvwxyz0123456789_";
/// The digits of the `#` text: lowercase RFC 4648 base32.
const BASE32: &[u8; 32] = b"abcdefghijklmnopqrstuvwxyz234567";
/// `#`, one digit for the top 4 bits, twelve digits of 5 bits each.
const NUMBER_TEXT_LEN: usize = 14;

const fn symbol(ch: u8) -> usize {
    match ch {
        b'a'..=b'z' => (ch - b'a' + 1) as usize,
        b'0'..=b'9' => (ch - b'0' + 27) as usize,
        b'_' => 37,
        _ => 0,
    }
}

/// An inclusive 32-bit arithmetic interval. Widen before multiplying
/// or computing the width: the full initial interval has width 2^32.
struct Interval {
    low: u32,
    high: u32,
}

impl Interval {
    const fn new() -> Self {
        Self {
            low: 0,
            high: u32::MAX,
        }
    }

    const fn width(&self) -> u64 {
        self.high as u64 - self.low as u64 + 1
    }

    const fn narrow(&mut self, start: u32, end: u32, total: u32) {
        let width = self.width();
        self.high = (self.low as u64 + width * end as u64 / total as u64 - 1) as u32;
        self.low = (self.low as u64 + width * start as u64 / total as u64) as u32;
    }

    const fn scaled(&self, code: u32, total: u32) -> u32 {
        (((code as u64 - self.low as u64 + 1) * total as u64 - 1) / self.width()) as u32
    }

    const fn can_shift(&self) -> bool {
        self.high < HALF || self.low >= HALF || (self.low >= QUARTER && self.high < 3 * QUARTER)
    }

    const fn defer(&self) -> bool {
        self.low < HALF && self.high >= HALF
    }

    const fn shift(&mut self) {
        if self.defer() {
            self.low -= QUARTER;
            self.high -= QUARTER;
        }
        self.low <<= 1;
        self.high = (self.high << 1) | 1;
    }
}

struct Encoder {
    interval: Interval,
    bits: u64,
    shifts: u32,
    pending: u32,
}

impl Encoder {
    const fn new() -> Self {
        Self {
            interval: Interval::new(),
            bits: 0,
            shifts: 0,
            pending: 0,
        }
    }

    const fn emit(&mut self, bit: bool) {
        self.bits = (self.bits << 1) | bit as u64;
        while self.pending != 0 {
            self.bits = (self.bits << 1) | !bit as u64;
            self.pending -= 1;
        }
    }

    const fn put(&mut self, start: u32, end: u32, total: u32) -> bool {
        self.interval.narrow(start, end, total);
        while self.interval.can_shift() {
            // Every shift emits or defers a bit. Reserve two for termination.
            if self.shifts == 61 {
                return false;
            }
            self.shifts += 1;
            if self.interval.defer() {
                self.pending += 1;
            } else {
                self.emit(self.interval.low >= HALF);
            }
            self.interval.shift();
        }
        true
    }

    const fn finish(mut self) -> u64 {
        self.pending += 1;
        self.emit(self.interval.low >= QUARTER);
        self.bits << (61 - self.shifts)
    }
}

struct Decoder {
    interval: Interval,
    code: u32,
    tail: u64,
}

impl Decoder {
    const fn new(number: u64) -> Self {
        Self {
            interval: Interval::new(),
            code: (number >> 31) as u32,
            tail: number << 33,
        }
    }

    const fn scaled(&self, total: u32) -> u32 {
        self.interval.scaled(self.code, total)
    }

    const fn consume(&mut self, start: u32, end: u32, total: u32) {
        self.interval.narrow(start, end, total);
        while self.interval.can_shift() {
            if self.interval.defer() {
                self.code -= QUARTER;
            }
            self.interval.shift();
            self.code = (self.code << 1) | (self.tail >> 63) as u32;
            self.tail <<= 1;
        }
    }
}

const ESCAPE: usize = 38;
const WORD_COUNT: usize = OFFSETS.len() - 1;

// Use the same flat ASCII dictionary and 16-bit offsets as C++. A table
// of &str values would store an extra pointer and length for each entry.
const fn dictionary_word(index: usize) -> &'static str {
    let offsets: &[u16] = &OFFSETS;
    let start = offsets[index] as usize;
    let end = offsets[index + 1] as usize;
    DICTIONARY.split_at(end).0.split_at(start).1
}

struct Row(&'static [u8]);

impl Row {
    const fn new(previous: usize) -> Self {
        let table: &'static [u8] = &MODEL;
        Self(table.split_at(22 * previous).1)
    }

    // Each nibble is a base-two frequency exponent, even symbol first.
    const fn weight(&self, symbol: usize) -> u32 {
        1 << ((self.0[symbol / 2] >> ((symbol % 2) * 4)) & 15)
    }

    const fn total(&self) -> u32 {
        u16::from_le_bytes([self.0[20], self.0[21]]) as u32
    }

    const fn start(&self, symbol: usize) -> u32 {
        let mut i = 0;
        let mut sum = 0;
        while i < symbol {
            sum += self.weight(i);
            i += 1;
        }
        sum
    }
}

const fn prefix(bytes: &[u8]) -> u16 {
    u16::from_be_bytes([bytes[0], bytes[1]])
}

// Only entries sharing the first two bytes can match. The dictionary is
// sorted by ASCII spelling, not by length or frequency.
const fn longest_word(input: &[u8]) -> Option<usize> {
    if input.len() < 3 {
        return None;
    }
    let key = prefix(input);
    let mut first = 0;
    let mut end = WORD_COUNT;
    while first < end {
        let mid = (first + end) / 2;
        if prefix(dictionary_word(mid).as_bytes()) < key {
            first = mid + 1;
        } else {
            end = mid;
        }
    }
    let mut best = None;
    let mut length = 0;
    while first < WORD_COUNT {
        let candidate = dictionary_word(first).as_bytes();
        if prefix(candidate) != key {
            break;
        }
        if candidate.len() > length && candidate.len() <= input.len() {
            let mut i = 2;
            while i < candidate.len() && input[i] == candidate[i] {
                i += 1;
            }
            if i == candidate.len() {
                best = Some(first);
                length = i;
            }
        }
        first += 1;
    }
    best
}

/// Input has already been validated and converted to lowercase ASCII.
/// A zero result means the complete payload would exceed 63 bits.
const fn compress(mut input: &[u8]) -> u64 {
    let mut encoder = Encoder::new();
    let mut previous = 0;
    loop {
        let word = longest_word(input);
        let next = if input.is_empty() {
            0
        } else if word.is_some() {
            ESCAPE
        } else {
            symbol(input[0])
        };
        let row = Row::new(previous);
        let start = row.start(next);
        if !encoder.put(start, start + row.weight(next), row.total()) {
            return 0;
        }
        if next == 0 {
            return encoder.finish();
        }
        previous = next;
        let advance = if let Some(index) = word {
            if !encoder.put(index as u32, index as u32 + 1, WORD_COUNT as u32) {
                return 0;
            }
            dictionary_word(index).len()
        } else {
            1
        };
        input = input.split_at(advance).1;
    }
}

/// A decoded name: the first `len` bytes of `bytes`. A length of zero
/// means the number is not the code of any name.
struct Readable {
    bytes: [u8; MAX_LEN],
    len: usize,
}

const NOT_A_NAME: Readable = Readable {
    bytes: [0; MAX_LEN],
    len: 0,
};

/// The name whose arithmetic code is exactly `number`, if there is one.
/// Constant so that the encoder can ask the question at compile time. Each
/// pass adds at least one byte, so the loop ends within `MAX_LEN + 1`
/// passes for every input.
const fn decompress(number: u64) -> Readable {
    // No arithmetic code is zero or has bit 63.
    if number == 0 || is_hash_name(number) {
        return NOT_A_NAME;
    }
    let mut decoder = Decoder::new(number);
    let mut previous = 0;
    let mut name = Readable {
        bytes: [0; MAX_LEN],
        len: 0,
    };
    loop {
        let row = Row::new(previous);
        let value = decoder.scaled(row.total());
        let mut next = 0;
        let mut start = 0;
        let mut end = row.weight(0);
        while value >= end {
            next += 1;
            start = end;
            end += row.weight(next);
        }
        if next == 0 {
            // Reject alternate segmentations and nonzero padding.
            return if name.len != 0 && compress(name.bytes.split_at(name.len).0) == number {
                name
            } else {
                NOT_A_NAME
            };
        }
        decoder.consume(start, end, row.total());
        previous = next;
        if next == ESCAPE {
            let count = WORD_COUNT as u32;
            let index = decoder.scaled(count);
            decoder.consume(index, index + 1, count);
            let word = dictionary_word(index as usize).as_bytes();
            if name.len + word.len() > MAX_LEN {
                return NOT_A_NAME;
            }
            let mut i = 0;
            while i < word.len() {
                name.bytes[name.len] = word[i];
                name.len += 1;
                i += 1;
            }
        } else {
            if name.len == MAX_LEN {
                return NOT_A_NAME;
            }
            name.bytes[name.len] = ALPHABET[next];
            name.len += 1;
        }
    }
}

/// C++ `psio::detail::seahash`: the hash behind a method name that does not
/// compress.
const fn seahash(input: &[u8]) -> u64 {
    const fn g(mut x: u64) -> u64 {
        const P: u64 = 0x6eed_0e9d_a4d9_4a4f;
        x = x.wrapping_mul(P);
        x ^= (x >> 32) >> (x >> 60);
        x.wrapping_mul(P)
    }
    let mut state: [u64; 4] = [
        0x16f1_1fe8_9b0d_677c,
        0xb480_a793_d8e6_c86c,
        0x6fe2_e5aa_f078_ebc9,
        0x14f9_94a4_c525_9381,
    ];
    let mut i = 0;
    while i < input.len() {
        let mut n: u64 = 0;
        let bytes = if input.len() - i < 8 {
            input.len() - i
        } else {
            8
        };
        let mut j = 0;
        while j < bytes {
            n = n.wrapping_add((input[i + j] as u64) << (j * 8));
            j += 1;
        }
        let slot = (i / 8) % 4;
        state[slot] = g(state[slot] ^ n);
        i += 8;
    }
    g(state[0] ^ state[1] ^ state[2] ^ state[3] ^ input.len() as u64)
}

/// Encode 1 to 256 ASCII letters, digits and underscores. ASCII case is
/// ignored even on the SeaHash fallback. Invalid text and empty text give 0.
///
/// A number that is not the code of a name is written as `#` and thirteen
/// lowercase base32 digits (`a`-`z`, `2`-`7`), most significant first: the
/// first digit is the top 4 bits, each of the others 5 bits. Only such a
/// number is accepted in that form: `#` text for zero, or for a number that
/// has a name, gives 0. So every nonzero number has exactly one text.
///
/// For every `n`, `method_to_number(&number_to_method(n)) == n`.
pub const fn method_to_number(name: &str) -> u64 {
    let input = name.as_bytes();
    if input.is_empty() || input.len() > MAX_LEN {
        return 0;
    }
    if input[0] == b'#' {
        if input.len() != NUMBER_TEXT_LEN {
            return 0;
        }
        let mut id = 0u64;
        let mut i = 1;
        while i < NUMBER_TEXT_LEN {
            let digit = match input[i] {
                b'a'..=b'z' => input[i] - b'a',
                b'2'..=b'7' => input[i] - b'2' + 26,
                _ => return 0,
            };
            // The first digit holds only the top four bits.
            if i == 1 && digit > 15 {
                return 0;
            }
            id = (id << 5) | digit as u64;
            i += 1;
        }
        // The name is the only text of a number that has one.
        return if decompress(id).len == 0 { id } else { 0 };
    }

    // Validate the entire input before allowing a fallback, including
    // bytes beyond the point where the arithmetic code would overflow.
    let mut buffer = [0; MAX_LEN];
    let mut i = 0;
    while i < input.len() {
        let ch = input[i].to_ascii_lowercase();
        if symbol(ch) == 0 {
            return 0;
        }
        buffer[i] = ch;
        i += 1;
    }
    let canonical = buffer.split_at(input.len()).0;
    let number = compress(canonical);
    if number != 0 {
        number
    } else {
        seahash(canonical) | HASH_BIT
    }
}

/// Whether a method ID carries a SeaHash payload (bit 63).
pub const fn is_hash_name(number: u64) -> bool {
    number & HASH_BIT != 0
}

/// The one text of a method number: the empty string for zero, the
/// canonical lowercase name when the number is the code of a name, and `#`
/// followed by the number's thirteen lowercase base32 digits otherwise.
pub fn number_to_method(number: u64) -> String {
    if number == 0 {
        return String::new();
    }
    let name = decompress(number);
    if name.len == 0 {
        let mut text = String::with_capacity(NUMBER_TEXT_LEN);
        text.push('#');
        text.push(BASE32[(number >> 60) as usize] as char);
        let mut shift = 60;
        while shift != 0 {
            shift -= 5;
            text.push(BASE32[(number >> shift) as usize & 31] as char);
        }
        text
    } else {
        name.bytes[..name.len].iter().map(|&b| b as char).collect()
    }
}
