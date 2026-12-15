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
    assert_eq!(rows.len(), 1538);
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
            if !is_hash_name(method) {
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
    assert_eq!(rows.len(), 617);
    for row in rows {
        let number: u64 = row[0].as_str().unwrap().parse().unwrap();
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
    // Null and noncanonical readable IDs must not coerce to a name.
    assert_eq!(number_to_method(0), "");
    assert_eq!(number_to_method(1), "");
    assert_eq!(number_to_method(method_to_number("a") | 1), "");
}

#[test]
fn tagged_methods_are_bounded_and_round_trip() {
    let text = "7Xy2_Qq9abcDef00".repeat(16);
    assert_eq!(text.len(), 256);
    let id = 0xae70_f2b8_c085_9888;
    assert_eq!(method_to_number(&text), id);
    assert_eq!(method_to_number(&text.to_ascii_lowercase()), id);
    assert!(is_hash_name(id));
    assert_eq!(number_to_method(id), "#ae70f2b8c0859888");
    assert_eq!(method_to_number(&format!("{text}a")), 0);
    // Invalid bytes after the arithmetic payload would already be full.
    assert_eq!(method_to_number(&format!("{}!", &text[..255])), 0);
    for number in [1 << 63, id, u64::MAX] {
        assert_eq!(method_to_number(&number_to_method(number)), number);
    }
    for invalid in [
        "#", "#short", "#0000000000000000", "#7fffffffffffffff",
        "#800000000000000", "#80000000000000000", "#800000000000000g",
        "#A000000000000000", "#a00000000000000F", "#ae70f2b8c0859888\n",
    ] {
        assert_eq!(method_to_number(invalid), 0, "{invalid:?}");
    }
}

#[test]
fn the_encoders_are_const_and_never_panic() {
    const TRANSFER: u64 = method_to_number("transfer");
    const ALICE: u64 = name_to_number("alice");
    const ALICE_ID: NameId = NameId::from_name("alice");
    assert_eq!(number_to_method(TRANSFER), "transfer");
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
        if !decoded.is_empty() {
            assert_eq!(method_to_number(&decoded), number);
        }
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
