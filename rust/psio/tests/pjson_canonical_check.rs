//! `pjson::validate` decides in place what re-encoding decides.
//!
//! `validate` walks a frame without writing or allocating
//! (`psio::pjson_check`). Its definition is the long way round: the frame is
//! well formed, and writing it again canonically gives the same bytes
//! (`pjson::validate_by_reencoding`). The two must give the same verdict on
//! every input; this test asks them about
//!
//! * the shared vectors (`fixtures/cpp-golden.json`), as written and in
//!   their canonical form;
//! * frames known to be well formed and not canonical;
//! * documents made here from a seeded generator, written canonically and
//!   lazily, and arrays of numbers laid out by hand (where the rule is the
//!   subtle one: a generic array of numbers that a typed array carries is
//!   not canonical, and whether binary64 carries a decimal is a question
//!   about the float nearest it);
//! * every frame above with bytes changed, cut, inserted and spliced.
//!
//! Nothing here reads outside the repository or leaves anything behind.
#![cfg(feature = "pjson")]

use psio::pjson;
use psio::pjson_json::{from_json, from_json_lazy};
use std::panic::{catch_unwind, AssertUnwindSafe};

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9e3779b97f4a7c15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
        z ^ (z >> 31)
    }
    fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }
}

fn unhex(text: &str) -> Vec<u8> {
    (0..text.len() / 2).map(|i| u8::from_str_radix(&text[2 * i..2 * i + 2], 16).unwrap()).collect()
}
fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// How many mutations of each frame; `PSIO_PJSON_CHECK_ROUNDS` asks for more.
fn rounds() -> usize {
    std::env::var("PSIO_PJSON_CHECK_ROUNDS").ok().and_then(|t| t.parse().ok()).unwrap_or(24)
}

#[derive(Default)]
struct Tally {
    frames: usize,
    well_formed: usize,
    canonical: usize,
    /// Well formed and refused: what the structural check alone would let by.
    refused_though_well_formed: usize,
}

/// One frame, asked of both.
fn ask(bytes: &[u8], tally: &mut Tally) {
    let in_place = catch_unwind(AssertUnwindSafe(|| pjson::validate(bytes).is_ok()))
        .unwrap_or_else(|_| panic!("validate panicked on {}", hex(bytes)));
    let rewritten = catch_unwind(AssertUnwindSafe(|| pjson::validate_by_reencoding(bytes).is_ok()))
        .unwrap_or_else(|_| panic!("validate_by_reencoding panicked on {}", hex(bytes)));
    assert_eq!(in_place, rewritten, "the in-place check and the re-encoding disagree on {}", hex(bytes));
    let well_formed = pjson::lazy::validate(bytes).is_ok();
    assert!(well_formed || !in_place, "canonical and not well formed: {}", hex(bytes));
    tally.frames += 1;
    tally.well_formed += well_formed as usize;
    tally.canonical += in_place as usize;
    tally.refused_though_well_formed += (well_formed && !in_place) as usize;
}

/// `frame` and what a few changes make of it.
fn ask_with_mutations(frame: &[u8], others: &[Vec<u8>], rng: &mut Rng, tally: &mut Tally) {
    ask(frame, tally);
    if frame.is_empty() {
        return;
    }
    for _ in 0..rounds() {
        let mut bad = frame.to_vec();
        match rng.below(8) {
            0 => {
                let at = rng.below(bad.len());
                bad[at] ^= 1 << rng.below(8);
            }
            1 => {
                let at = rng.below(bad.len());
                bad[at] = rng.next() as u8;
            }
            2 => bad.truncate(rng.below(bad.len())),
            3 => {
                let at = rng.below(bad.len() + 1);
                bad.insert(at, rng.next() as u8);
            }
            4 => {
                let at = rng.below(bad.len());
                bad.remove(at);
            }
            5 => {
                // A small change to a byte: an offset, a count or a width
                // that is one off.
                let at = rng.below(bad.len());
                bad[at] = bad[at].wrapping_add(if rng.below(2) == 0 { 1 } else { 0xFF });
            }
            6 => {
                // Another frame in the place of some bytes.
                let other = &others[rng.below(others.len())];
                let at = rng.below(bad.len());
                let end = (at + rng.below(4)).min(bad.len());
                bad.splice(at..end, other.iter().copied());
            }
            _ => {
                for _ in 0..1 + rng.below(3) {
                    let at = rng.below(bad.len());
                    bad[at] = [0x00, 0x01, 0xFF, 0x20, 0xB0, 0xC0, 0xC1, 0x70, 0x63, 0x90][rng.below(10)];
                }
            }
        }
        ask(&bad, tally);
    }
}

// ── Documents ───────────────────────────────────────────────────────────────

fn json_number(rng: &mut Rng) -> String {
    match rng.below(12) {
        0 => rng.below(20).to_string(),
        1 => format!("-{}", rng.below(300)),
        2 => rng.next().to_string(),
        3 => format!("-{}", rng.next() >> rng.below(40)),
        4 => format!("{}{}", rng.next(), rng.next()),
        5 => format!("{}.{}", rng.below(1000), 1 + rng.below(999)),
        6 => format!("{}e{}", 1 + rng.below(9999), rng.below(60) as i32 - 30),
        7 => format!("{:e}", f64::from_bits(rng.next()).abs().min(1e300).max(1e-300)),
        8 => format!("{}", (rng.next() % 2_000_000) as f64 / 64.0),
        9 => format!("{}e{}", rng.next() % 100_000_000_000_000_000, rng.below(40) as i32 - 20),
        10 => format!("-0.{}", 1 + rng.below(99)),
        _ => format!("{}", rng.below(70_000)),
    }
}

fn json_string(rng: &mut Rng) -> String {
    let words = ["", "a", "id", "name", "héllo", "中", "😀", "x y", "line\\nbreak", "q\\\"uote", "\\u00e9", "tab\\t"];
    format!("\"{}\"", words[rng.below(words.len())])
}

fn json_value(rng: &mut Rng, depth: usize) -> String {
    let leaf = depth >= 4;
    match rng.below(if leaf { 5 } else { 11 }) {
        0 => "null".into(),
        1 => if rng.below(2) == 0 { "true" } else { "false" }.into(),
        2 | 3 => json_number(rng),
        4 => json_string(rng),
        5 => {
            // Numbers only: a typed array, or not.
            let n = rng.below(6);
            format!("[{}]", (0..n).map(|_| json_number(rng)).collect::<Vec<_>>().join(","))
        }
        6 => {
            // Objects of one shape: a row array.
            let names = ["x", "y", "name", "k"];
            let k = 1 + rng.below(3);
            let n = rng.below(4);
            let row = |rng: &mut Rng| {
                format!("{{{}}}", (0..k).map(|j| format!("\"{}\":{}", names[j], json_value(rng, depth + 2))).collect::<Vec<_>>().join(","))
            };
            format!("[{}]", (0..n).map(|_| row(rng)).collect::<Vec<_>>().join(","))
        }
        7 | 8 => {
            let n = rng.below(5);
            format!("[{}]", (0..n).map(|_| json_value(rng, depth + 1)).collect::<Vec<_>>().join(","))
        }
        _ => {
            let n = rng.below(5);
            let long = "k".repeat(250 + rng.below(12));
            let member = |rng: &mut Rng, j: usize| {
                let name = match rng.below(9) {
                    0 => long.clone(),
                    1 => "é".into(),
                    _ => format!("m{j}"),
                };
                format!("\"{name}\":{}", json_value(rng, depth + 1))
            };
            format!("{{{}}}", (0..n).map(|j| member(rng, j)).collect::<Vec<_>>().join(","))
        }
    }
}

// ── Arrays of numbers, laid out by hand ─────────────────────────────────────

fn integer_frame(negative: bool, magnitude: u128) -> Vec<u8> {
    if magnitude <= 15 {
        return vec![(if negative && magnitude != 0 { 0x30 } else { 0x20 }) | magnitude as u8];
    }
    let bc = (128 - magnitude.leading_zeros() as usize + 7) / 8;
    let mut out = vec![(if negative { 0x50 } else { 0x40 }) | (bc as u8 - 1)];
    out.extend_from_slice(&magnitude.to_le_bytes()[..bc]);
    out
}

fn varuint(v: u32) -> Vec<u8> {
    let n = if v <= 0x3F { 1 } else if v <= 0x3FFF { 2 } else if v <= 0x3F_FFFF { 3 } else { 4 };
    let mut out = vec![((n as u8 - 1) << 6) | (v & 0x3F) as u8];
    let mut high = v >> 6;
    for _ in 1..n {
        out.push(high as u8);
        high >>= 8;
    }
    out
}

fn decimal_frame(negative: bool, magnitude: u128, scale: i32) -> Vec<u8> {
    let mantissa = if negative { (magnitude as i128).wrapping_neg() } else { magnitude as i128 };
    let zigzag = ((mantissa << 1) ^ (mantissa >> 127)) as u128;
    let bc = ((128 - zigzag.leading_zeros() as usize + 7) / 8).max(1);
    let mut out = vec![0x70 | (bc as u8 - 1)];
    out.extend_from_slice(&zigzag.to_le_bytes()[..bc]);
    out.extend(varuint(((scale << 1) ^ (scale >> 31)) as u32));
    out
}

/// The decimal a float is written as (`{:e}`): its digits and exponent.
fn shortest(f: f64) -> (u128, i32) {
    let text = format!("{:e}", f.abs());
    let (digits, exponent) = text.split_once('e').unwrap();
    let (whole, fraction) = digits.split_once('.').unwrap_or((digits, ""));
    let mut magnitude: u128 = format!("{whole}{fraction}").parse().unwrap();
    let mut scale = exponent.parse::<i32>().unwrap() - fraction.len() as i32;
    while magnitude != 0 && magnitude % 10 == 0 {
        magnitude /= 10;
        scale += 1;
    }
    (magnitude, scale)
}

fn float_bits(rng: &mut Rng) -> f64 {
    match rng.below(8) {
        0 => f64::from_bits(rng.next()),
        1 => (rng.next() % 1_000_000) as f64 / 8.0,
        2 => (rng.next() >> rng.below(20)) as f64,
        3 => [0.1, 0.5, 1e23, 1e22, 5e-324, 1.7976931348623157e308, 2.2250738585072014e-308, 0.3, 1e16, 9007199254740992.0, 18446744073709551616.0, 3.4028236692093846e38, 1e38][rng.below(13)],
        4 => f64::from_bits(rng.next() & 0x800F_FFFF_FFFF_FFFF | (rng.below(4) as u64) << 52),
        5 => f64::from_bits(rng.next()) % 1e6,
        6 => (rng.below(100_000) as f64) * 10f64.powi(rng.below(40) as i32 - 5),
        _ => -(rng.below(4_000) as f64),
    }
}

fn number_frame(rng: &mut Rng) -> Vec<u8> {
    let negative = rng.below(4) == 0;
    match rng.below(16) {
        0 => integer_frame(negative, rng.below(16) as u128),
        1 => integer_frame(negative, (rng.next() >> rng.below(64)) as u128),
        2 => integer_frame(negative, (rng.next() as u128) << rng.below(64) | rng.next() as u128),
        // Digits and zeros: what binary64 may carry.
        3 => integer_frame(negative, (1 + rng.next() % 99_999) as u128 * 10u128.pow(rng.below(33) as u32)),
        4 => integer_frame(negative, 9_007_199_254_740_000 + (rng.next() % 2_000) as u128),
        5 => integer_frame(negative, rng.next() as u128 % 1_000_000_000_000_000_000),
        // Decimals: the shortest form of a float, and its neighbours.
        6 | 7 => {
            let f = float_bits(rng);
            if !f.is_finite() || f == 0.0 {
                return decimal_frame(negative, 15, -1);
            }
            let (magnitude, scale) = shortest(f);
            let magnitude = match rng.below(4) {
                0 => magnitude + 1,
                1 => magnitude.saturating_sub(1).max(1),
                _ => magnitude,
            };
            decimal_frame(negative, magnitude, scale)
        }
        8 => decimal_frame(negative, 1 + rng.next() as u128 % 99_999_999_999_999_999, rng.below(700) as i32 - 350),
        9 => decimal_frame(negative, 1 + rng.below(9_999) as u128, rng.below(800) as i32 - 400),
        10 => decimal_frame(negative, (rng.next() as u128) << rng.below(64) | 1, -(rng.below(40) as i32)),
        11 => decimal_frame(negative, 1 + rng.below(999) as u128, rng.below(80) as i32 - 30),
        12 | 13 => {
            let mut out = vec![0x63];
            out.extend_from_slice(&float_bits(rng).to_le_bytes());
            out
        }
        14 => {
            let mut out = vec![0x62];
            out.extend_from_slice(&match rng.below(3) {
                0 => f32::from_bits(rng.next() as u32),
                1 => float_bits(rng) as f32,
                _ => rng.below(1 << 26) as f32,
            }
            .to_le_bytes());
            out
        }
        _ => {
            let mut out = vec![0x61];
            out.extend_from_slice(&(rng.next() as u16).to_le_bytes());
            out
        }
    }
}

/// A generic array of `elements`, laid out as the canonical writer lays one
/// out: contiguous, the narrowest offsets.
fn generic_array(elements: &[Vec<u8>]) -> Vec<u8> {
    let size: usize = elements.iter().map(Vec::len).sum();
    let code = match size {
        0..=0xFF => 0u8,
        0x100..=0xFFFF => 1,
        _ => 2,
    };
    let mut out = vec![0xB0, code];
    let mut offsets = Vec::new();
    for element in elements {
        offsets.extend_from_slice(&((out.len() - 2) as u32).to_le_bytes()[..code as usize + 1]);
        out.extend_from_slice(element);
    }
    out.extend(offsets);
    out.extend_from_slice(&(elements.len() as u16).to_le_bytes());
    out
}

fn number_array(rng: &mut Rng) -> Vec<u8> {
    let most = if rng.below(8) == 0 { 40 } else { 5 };
    let n = 1 + rng.below(most);
    // Of one kind more often than chance would have it: the typed-array
    // rule turns on all of them.
    let kind = rng.below(4);
    let elements: Vec<Vec<u8>> = (0..n)
        .map(|_| {
            for _ in 0..40 {
                let frame = number_frame(rng);
                let wanted = match kind {
                    0 => true,
                    1 => frame[0] >> 4 == 6 || frame[0] >> 4 == 7,
                    2 => frame[0] >> 4 != 6,
                    _ => frame.len() >= 7,
                };
                if wanted {
                    return frame;
                }
            }
            number_frame(rng)
        })
        .collect();
    generic_array(&elements)
}

// ── The test ────────────────────────────────────────────────────────────────

#[test]
fn the_in_place_check_decides_what_re_encoding_decides() {
    let mut rng = Rng(0x5eed_0f_c0de_2026);
    let mut frames: Vec<Vec<u8>> = Vec::new();

    // The shared vectors.
    let all: serde_json::Value = serde_json::from_str(include_str!("fixtures/cpp-golden.json")).unwrap();
    let mut shared = 0;
    for row in all.as_array().unwrap() {
        for key in ["wire_hex", "canonical_hex", "pjson_hex", "hex"] {
            if let (Some(text), true) = (row[key].as_str(), row["format"].as_str().is_some_and(|f| f.contains("pjson"))) {
                frames.push(unhex(text));
                shared += 1;
            }
        }
    }
    assert!(shared > 50, "{shared} shared pjson vectors");

    // Well formed and not canonical, canonical, and neither.
    let named = [
        "b0002122230001020300", "b50102030300", "b70000", "b0000000", "70020c", "4007", "01", "410500", "700a00",
        "701403", "700201", "6b000000000000f83f", "701e01", "630100000000f8ff7f", "63000000000000f87f",
        "915c7530306539", "90c3a9", "b0012122000001000200", "b501020200", "b50000",
        "b000c00078211100010100000100", "c100010000000111782100000100", "b60100020003000300",
        "639a9999999999b93f", "62cdcccc3d", "630000000000001440", "ba9a9999999999b93f9a9999999999c93f0200",
        "b00070020170040100030200", "90ff", "915c7564383030", "9122", "00", "10", "11", "12", "20", "2f", "30", "31",
        "c0000000", "c0010000", "b0010000", "b000000000", "9068c3a96c6c6f", "90eda080", "90f4908080", "90c080",
        "a0", "a00102", "a1", "400f", "4010", "40ff", "410001", "5010", "500f", "5000", "4f00000000000000000000000000000080",
        "7fffffffffffffffffffffffffffffffff01", "7fffffffffffffffffffffffffffffffff02", "700100", "700102", "70024c",
        "7002818000", "70024000", "6100fc", "6101fc", "61007e", "62000080ff", "620000c07f", "620100807f",
        "c10002000000010100000111e57879212200012324000100040200",
    ];
    for text in named {
        frames.push(unhex(text));
    }
    let named_count = named.len();

    // Documents: canonical, lazy, and the canonical pass over the lazy.
    for _ in 0..2_500 {
        let json = json_value(&mut rng, 0);
        if let Ok(frame) = from_json(&json) {
            frames.push(frame);
        }
        if let Ok(frame) = from_json_lazy(&json) {
            if let Ok(canonical) = pjson::canonicalize(&frame) {
                frames.push(canonical);
            }
            frames.push(frame);
        }
    }
    // Arrays of numbers.
    for _ in 0..6_000 {
        frames.push(number_array(&mut rng));
    }
    // ... and inside something: an object member, a row's field.
    for _ in 0..300 {
        let inner = number_array(&mut rng);
        let mut object = vec![0xC0, 0];
        object.push(b'k');
        object.extend_from_slice(&inner);
        let size = object.len() - 2;
        if size > 0xFF {
            continue;
        }
        object.push(pjson::key_hash8(b"k"));
        object.extend_from_slice(&[0, 1, 1, 0]);
        frames.push(object);
    }
    // Deep: each level an array of one array, to the limit and past it.
    for depth in [1usize, 2, 63, 64, 65, 66, 70] {
        let mut frame = vec![0x20];
        for _ in 0..depth {
            frame = generic_array(&[frame, vec![0x00]]);
        }
        frames.push(frame);
    }

    let mut tally = Tally::default();
    let others = frames.clone();
    for frame in &frames {
        ask_with_mutations(frame, &others, &mut rng, &mut tally);
    }
    // Any bytes at all.
    for _ in 0..40_000 {
        let len = rng.below(24);
        let noise: Vec<u8> = (0..len).map(|_| rng.next() as u8).collect();
        ask(&noise, &mut tally);
    }
    println!(
        "{} frames ({} generated before mutation, {named_count} named): {} well formed, {} canonical, {} well formed and refused",
        tally.frames,
        frames.len(),
        tally.well_formed,
        tally.canonical,
        tally.refused_though_well_formed
    );
    assert!(tally.frames > 250_000, "{} frames", tally.frames);
    assert!(tally.canonical > 10_000, "{} canonical", tally.canonical);
    assert!(tally.refused_though_well_formed > 2_000, "{} refused though well formed", tally.refused_though_well_formed);
}

/// The examples the structural check lets by and the canonical one refuses,
/// by name.
#[test]
fn the_examples() {
    for (frame, canonical) in [
        ("b0002122230001020300", false),
        ("b50102030300", true),
        ("b70000", false),
        ("b0000000", true),
        ("70020c", false),
        ("4007", false),
        ("01", false),
        ("915c7530306539", false),
        ("90c3a9", true),
        ("90ff", false),
    ] {
        let bytes = unhex(frame);
        assert_eq!(pjson::validate(&bytes).is_ok(), canonical, "{frame}");
        assert_eq!(pjson::validate_by_reencoding(&bytes).is_ok(), canonical, "{frame}");
    }
    // The four refusals say which they are.
    let why = |frame: &str| pjson::validate(&unhex(frame)).unwrap_err().0;
    assert_eq!(why("01"), "pjson: not a well-formed frame");
    assert_eq!(why("4007"), "pjson: a well-formed frame that is not the canonical encoding of its value");
    assert_eq!(why("90ff"), "pjson: a string or a member name is not UTF-8: it has no canonical form");
    let mut deep = vec![0x20];
    for _ in 0..66 {
        let mut outer = vec![0xB0, 0];
        outer.extend_from_slice(&deep);
        outer.extend_from_slice(&[0, 1, 0]);
        deep = outer;
    }
    assert_eq!(pjson::validate(&deep).unwrap_err().0, "pjson: max validation depth exceeded");
}
