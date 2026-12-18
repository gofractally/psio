//! `psio::compress_name` against C++ (RG2).
//!
//! `conformance/name-vectors.json` is written by the C++ functions
//! themselves (`cpp/tests/name_conformance_emit.cpp`) and shared by every
//! language: for each name, `method_to_number`, `number_to_method` of that,
//! `name_to_number`, `number_to_name` of that; and for each number, both
//! decoders.

use psio::compress_name::{
    is_hash_name, method_to_number, name_to_number, number_to_method, number_to_name, NameId,
};

fn fixture() -> serde_json::Value {
    serde_json::from_str(include_str!("../../../conformance/name-vectors.json")).unwrap()
}

#[test]
fn every_name_has_the_number_cpp_gives_it() {
    let fixture = fixture();
    let rows = fixture["names"].as_array().unwrap();
    assert_eq!(fixture["version"], 2);
    assert_eq!(rows.len(), 1570);
    let (mut compressed, mut hashed, mut names) = (0, 0, 0);
    for row in rows {
        let text = |i: usize| row[i].as_str().unwrap();
        let number = |i: usize| text(i).parse::<u64>().unwrap();
        let name = text(0);
        let method = method_to_number(name);
        assert_eq!(method, number(1), "method_to_number({name:?})");
        assert_eq!(number_to_method(method), text(2), "number_to_method({method}) of {name:?}");
        let id = name_to_number(name);
        assert_eq!(id, number(3), "name_to_number({name:?})");
        assert_eq!(number_to_name(id), text(4), "number_to_name({id}) of {name:?}");
        // A number is a name's only if it decodes to the name.
        if method != 0 {
            assert_eq!(method_to_number(&number_to_method(method)), method, "{name:?}");
            if !is_hash_name(method) && !name.starts_with('#') {
                assert_eq!(number_to_method(method), name.to_ascii_lowercase());
            }
        }
        if id != 0 {
            assert_eq!(number_to_name(id), name);
            names += 1;
        }
        if method != 0 && !name.starts_with('#') {
            if is_hash_name(method) {
                hashed += 1;
            } else {
                compressed += 1;
            }
        }
    }
    // The fixture exercises every path.
    assert!(compressed > 300 && hashed > 50 && names > 300, "{compressed} {hashed} {names}");
}

#[test]
fn every_number_has_the_text_cpp_gives_it() {
    let fixture = fixture();
    let rows = fixture["numbers"].as_array().unwrap();
    assert_eq!(rows.len(), 685);
    for row in rows {
        let number: u64 = row[0].as_str().unwrap().parse().unwrap();
        assert_eq!(method_to_number(&number_to_method(number)), number);
        assert_eq!(number_to_method(number), row[1].as_str().unwrap(), "number_to_method({number})");
        assert_eq!(number_to_name(number), row[2].as_str().unwrap(), "number_to_name({number})");
    }
}

/// The method grammar, hash tag and SeaHash vectors are independent
/// of the learned frequencies. C++ pins the arithmetic IDs in the fixture.
#[test]
fn method_spellings_preserve_every_symbol_except_ascii_case() {
    assert_eq!(method_to_number(""), 0);
    for name in ["?", "what?", "hello ", "a-b", "a\n", "a\0b", "é", "K"] {
        assert_eq!(method_to_number(name), 0, "{name:?}");
    }
    for name in ["closeP2P", "List_V2", "3DS", "pay_99", "_0", "123", "_"] {
        let id = method_to_number(name);
        assert_ne!(id, 0);
        assert!(!is_hash_name(id));
        assert_eq!(number_to_method(id), name.to_ascii_lowercase());
        assert_eq!(id, method_to_number(&name.to_ascii_uppercase()));
    }
    assert_ne!(method_to_number("closeP2P"), method_to_number("closepip"));
    assert_ne!(method_to_number("a_b"), method_to_number("aqb"));
    // Zero has the empty text. A number that is not the code of a name
    // must not coerce to one: its text is its base32 digits.
    assert_eq!(number_to_method(0), "");
    assert_eq!(number_to_method(1), "#aaaaaaaaaaaab");
    let padded = method_to_number("getSymbolType") | 1;
    assert_eq!(number_to_method(padded), "#eqhwqehm2aaab");
}

#[test]
fn tagged_methods_are_bounded_and_round_trip() {
    let text = "7Xy2_Qq9abcDef00".repeat(16);
    assert_eq!(text.len(), 256);
    let id = 0xae70_f2b8_c085_9888;
    assert_eq!(method_to_number(&text), id);
    assert_eq!(method_to_number(&text.to_ascii_lowercase()), id);
    assert!(is_hash_name(id));
    assert_eq!(number_to_method(id), "#k44hsxdailgei");
    assert_eq!(method_to_number(&format!("{text}a")), 0);
    // Invalid bytes after the arithmetic payload would already be full.
    assert_eq!(method_to_number(&format!("{}!", &text[..255])), 0);
    for number in [1 << 63, id, u64::MAX] {
        assert_eq!(method_to_number(&number_to_method(number)), number);
    }
    for invalid in [
        "#", "#short", "#aaaaaaaaaaaaa", "#aaaaaaaaaaab", "#aaaaaaaaaaaaab",
        "#Aaaaaaaaaaaab", "#aaaaaaaaaaaaB", "#K44HSXDAILGEI", "#k44hsxdailgei\n",
        "#qaaaaaaaaaaaa", "#7aaaaaaaaaaaa", "#aaaaaaaaaaaa1", "#aaaaaaaaaaaa0",
        "#aaaaaaaaaaaa8", "#aaaaaaaaaaaa_", "#aaaaaaaaaaaa\u{e9}",
        // The sixteen hex digits of the first version.
        "#ae70f2b8c0859888", "#0000000000000001", "#ffffffffffffffff",
    ] {
        assert_eq!(method_to_number(invalid), 0, "{invalid:?}");
    }
}

/// Every nonzero number has exactly one text, and the text reads back as
/// the number: the name when the number is the code of one, otherwise `#`
/// and thirteen lowercase base32 digits, whatever bit 63 is.
#[test]
fn every_number_has_one_text_that_reads_back() {
    assert_eq!(method_to_number(""), 0);
    assert_eq!(number_to_method(0), "");
    // Accepted: numbers that are no name's, with bit 63 clear.
    for (text, number) in [
        ("#aaaaaaaaaaaab", 1u64),
        ("#h777777777777", i64::MAX as u64),
        ("#aci2fm6e2xtpp", 0x0123_4567_89ab_cdef),
        ("#hpyaaaaaaaaab", 0x77e0_0000_0000_0001),
        ("#iaaaaaaaaaaaa", 1 << 63),
        ("#p777777777777", u64::MAX),
        ("#ndisaksuyntjs", 0xd1a2_4054_a986_cd32),
    ] {
        assert_eq!(method_to_number(text), number, "{text}");
        assert_eq!(number_to_method(number), text);
    }
    // Refused: the number has a name, which is its only text.
    let transfer = method_to_number("transfer");
    assert_eq!(transfer, 0x77e0_0000_0000_0000);
    assert_eq!(method_to_number("#hpyaaaaaaaaaa"), 0);
    assert_eq!(method_to_number("#eqhwqehm2aaaa"), 0); // getsymboltype
    assert_eq!(number_to_method(transfer), "transfer");
    // Refused: zero, upper-case digits, more than 64 bits.
    assert_eq!(method_to_number("#aaaaaaaaaaaaa"), 0);
    assert_eq!(method_to_number("#H777777777777"), 0);
    assert_eq!(method_to_number("#q777777777777"), 0);
    // The length bound is unchanged.
    assert!(is_hash_name(method_to_number(&"a".repeat(256))));
    assert_eq!(method_to_number(&"a".repeat(257)), 0);

    let check = |number: u64| {
        let text = number_to_method(number);
        assert_eq!(method_to_number(&text), number, "{number:#x} {text:?}");
        assert_eq!(text.is_empty(), number == 0);
        assert_eq!(is_hash_name(number) && !text.starts_with('#'), false);
        if let Some(digits) = text.strip_prefix('#') {
            // Thirteen base32 digits, the first of four bits.
            assert_eq!(digits.len(), 13);
            let value = digits.bytes().fold(0u128, |value, digit| {
                let digit = b"abcdefghijklmnopqrstuvwxyz234567".iter().position(|&c| c == digit);
                value << 5 | digit.unwrap() as u128
            });
            assert_eq!(value, number as u128);
        }
    };
    for number in [0, 1, 2, (1 << 63) - 1, 1 << 63, (1 << 63) + 1, u64::MAX, u64::MAX - 1] {
        check(number);
    }
    for bit in 0..64 {
        check(1 << bit);
        check((1u64 << bit) - 1);
        check(!0u64 << bit);
        check(transfer ^ (1 << bit));
    }
    let mut state = 0x2545_f491_4f6c_dd1du64;
    for round in 0..6000 {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        check(state);
        check(state >> (round % 64));
        check(state & !(1 << 63));
    }
}

#[test]
fn the_encoders_are_const_and_never_panic() {
    const TRANSFER: u64 = method_to_number("transfer");
    const ALICE: u64 = name_to_number("alice");
    const ALICE_ID: NameId = NameId::from_name("alice");
    assert_eq!(number_to_method(TRANSFER), "transfer");
    // The '#' form is decided in a constant too: it needs the decoder.
    const NO_NAME: u64 = method_to_number("#aaaaaaaaaaaab");
    const NO_NAME_HIGH: u64 = method_to_number("#p777777777777");
    const HAS_NAME: u64 = method_to_number("#hpyaaaaaaaaaa");
    const ARBITRARY: u64 = method_to_number("#aci2fm6e2xtpp");
    const _: () = assert!(NO_NAME == 1 && NO_NAME_HIGH == u64::MAX && HAS_NAME == 0);
    const _: () = assert!(TRANSFER == 0x77e0_0000_0000_0000 && ARBITRARY == 0x0123_4567_89ab_cdef);
    assert_eq!(number_to_name(ALICE), "alice");
    assert_eq!(ALICE_ID.value, ALICE);

    // Any text and any number: an answer, not a panic.
    let mut state = 0x9e37_79b9_7f4a_7c15u64;
    let mut next = move || {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        state
    };
    for round in 0..20_000 {
        let length = (next() % 40) as usize;
        let bytes: Vec<u8> = (0..length)
            .map(|_| if round % 2 == 0 { b"abcxyz019-_#?AZ \x7f"[(next() % 17) as usize] } else { next() as u8 })
            .collect();
        let text = String::from_utf8_lossy(&bytes);
        let method = method_to_number(&text);
        let canonical = number_to_method(method);
        assert_eq!(method_to_number(&canonical), method);
        number_to_name(name_to_number(&text));
        let number = next();
        let decoded = number_to_method(number);
        assert!(!decoded.is_empty());
        assert_eq!(method_to_number(&decoded), number);
        number_to_name(number);
    }
}

/// A number is a name's only if it decodes to the name: a doubled hyphen
/// has no frequency in the model, so its code reads back as another text
/// and the text is not a name. (A number still decodes to some text;
/// compare `name_to_number(&number_to_name(n)) == n` to know a number is a
/// name's.)
#[test]
fn a_text_whose_code_does_not_read_back_is_not_a_name() {
    assert_eq!(name_to_number("alice"), 6697231);
    assert_eq!(name_to_number("x--b"), 0);
    assert_eq!(name_to_number("a--b"), 0);
    assert_eq!(number_to_name(690109440766), "x-wqulitcebeu");
    assert_ne!(name_to_number(&number_to_name(690109440766)), 690109440766);
    assert!("x--b".parse::<NameId>().is_err());
}

#[test]
fn name_id_is_the_cpp_record() {
    let id: NameId = "alice".parse().unwrap();
    assert_eq!(id.to_string(), "alice");
    assert_eq!(id, NameId::from_name("alice"));
    assert_eq!("".parse::<NameId>().unwrap(), NameId::default());
    assert!("not a name".parse::<NameId>().is_err());
    assert!("1abc".parse::<NameId>().is_err());
    // definitionWillNotChange record of one u64: eight bytes, no header.
    assert_eq!(psio::to_pssz(&id), id.value.to_le_bytes());
    assert_eq!(psio::from_pssz::<NameId>(&psio::to_pssz(&id)).unwrap(), id);
    assert_eq!(psio::to_key(&id), id.value.to_be_bytes());
    let (schema, root) = psio::pssz::schema_ir::schema_for::<NameId>().unwrap();
    assert_eq!(root, psio::pssz::schema_ir::AnyType::named("name_id"));
    assert!(schema.get("name_id").is_some());
}

/// The cases of the JS suite (`js/src/test/compress-name.test.ts`).
#[test]
fn the_cases_of_the_js_suite() {
    assert_eq!(method_to_number(""), 0);
    assert_eq!(number_to_method(0), "");
    for name in ["hello", "world", "test", "name", "get", "set", "run", "init", "transfer", "balance", "account"] {
        let number = method_to_number(name);
        assert_ne!(number, 0, "{name}");
        assert!(!is_hash_name(number), "{name}");
        assert_eq!(number_to_method(number), name);
    }
    let long = method_to_number("thisisaverylongnamethatwontcompress");
    assert!(is_hash_name(long));
    assert!(number_to_method(long).starts_with('#'));
    for letter in 'a'..='z' {
        let name = letter.to_string();
        let number = method_to_number(&name);
        assert_ne!(number, 0);
        assert_eq!(number_to_method(number), name);
    }
}
