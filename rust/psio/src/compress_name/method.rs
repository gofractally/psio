//! Method numbers: 63 bits of arithmetic coding, or a tagged SeaHash.
//! Independent of the identifier tables in `super::tables`.

use super::method_model::{DICTIONARY, MODEL, OFFSETS};

const HASH_BIT: u64 = 1 << 63;
const MAX_LEN: usize = 256;
const QUARTER: u32 = 1 << 30;
const HALF: u32 = 1 << 31;
const ALPHABET: &[u8; 38] = b"\0abcdefghijklmnopqrstuvwxyz0123456789_";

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

    fn scaled(&self, code: u32, total: u32) -> u32 {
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
    fn new(number: u64) -> Self {
        Self {
            interval: Interval::new(),
            code: (number >> 31) as u32,
            tail: number << 33,
        }
    }

    fn scaled(&self, total: u32) -> u32 {
        self.interval.scaled(self.code, total)
    }

    fn consume(&mut self, start: u32, end: u32, total: u32) {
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

fn decompress(number: u64) -> String {
    let mut decoder = Decoder::new(number);
    let mut previous = 0;
    let mut name = String::new();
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
            return if !name.is_empty() && compress(name.as_bytes()) == number {
                name
            } else {
                String::new()
            };
        }
        decoder.consume(start, end, row.total());
        previous = next;
        if next == ESCAPE {
            let count = WORD_COUNT as u32;
            let index = decoder.scaled(count);
            decoder.consume(index, index + 1, count);
            let word = dictionary_word(index as usize);
            if name.len() + word.len() > MAX_LEN {
                return String::new();
            }
            name.push_str(word);
        } else {
            if name.len() == MAX_LEN {
                return String::new();
            }
            name.push(ALPHABET[next] as char);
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
/// ignored even on the SeaHash fallback. A tagged ID is written as `#`
/// and sixteen lowercase hex digits. Invalid text and empty text give 0.
///
/// For every returned number `n`, `method_to_number(&number_to_method(n)) == n`.
pub const fn method_to_number(name: &str) -> u64 {
    let input = name.as_bytes();
    if input.is_empty() || input.len() > MAX_LEN {
        return 0;
    }
    if input[0] == b'#' {
        if input.len() != 17 {
            return 0;
        }
        let mut id = 0u64;
        let mut i = 1;
        while i < 17 {
            let nibble = match input[i] {
                b'0'..=b'9' => input[i] - b'0',
                b'a'..=b'f' => input[i] - b'a' + 10,
                _ => return 0,
            };
            id = (id << 4) | nibble as u64;
            i += 1;
        }
        return if is_hash_name(id) { id } else { 0 };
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

/// The canonical lowercase name or `#` followed by sixteen lowercase hex
/// digits. Zero and malformed arithmetic codes produce the empty string.
pub fn number_to_method(number: u64) -> String {
    if number == 0 {
        String::new()
    } else if is_hash_name(number) {
        format!("#{number:016x}")
    } else {
        decompress(number)
    }
}
