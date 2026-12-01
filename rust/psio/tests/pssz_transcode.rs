//! `pssz::dynamic::transcode::JsonTranscoder` writes the text
//! `pssz::dynamic::json::pssz_to_json` writes, for every vector of
//! conformance/pssz-vectors.json and for mutations of them.

use psio::pssz::dynamic::json::{pssz_to_json, pssz_to_json_with, CustomHandlers};
use psio::pssz::dynamic::transcode::JsonTranscoder;
use psio::pssz::schema_ir::{AnyType, Schema};
use psio::json::JsonFormat;
use psio::{IJson, Json, Pssz};

#[derive(serde::Deserialize)]
struct TypeRow {
    id: String,
    ir: bool,
}
#[derive(serde::Deserialize)]
struct Vector {
    name: String,
    r#type: String,
    format: String,
    hex: String,
}
#[derive(serde::Deserialize)]
struct Corpus {
    schema_ir: String,
    types: Vec<TypeRow>,
    vectors: Vec<Vector>,
}

fn unhex(text: &str) -> Vec<u8> {
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).expect("hex")).collect()
}

fn corpus() -> (Schema, Corpus) {
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pssz-vectors.json");
    let corpus: Corpus = serde_json::from_str(&std::fs::read_to_string(path).expect("the corpus")).expect("JSON");
    let schema = psio::pssz::decode_strict::<Pssz, Schema>(&unhex(&corpus.schema_ir)).expect("the schema");
    (schema, corpus)
}

struct Tally {
    values: usize,
    same_text: usize,
    both_reject: usize,
    all_direct: usize,
}

/// One value through both paths. They must agree: the same text, or both an
/// error (the transcoder also refuses a record with unknown fields).
fn agree<F: JsonFormat>(
    name: &str,
    schema: &Schema,
    ty: &AnyType,
    handlers: Option<&CustomHandlers>,
    bytes: &[u8],
    tally: &mut Tally,
) {
    let slow = match handlers {
        Some(h) => pssz_to_json_with::<F>(schema, ty, bytes, h),
        None => pssz_to_json::<F>(schema, ty, bytes),
    };
    let Ok(transcoder) = JsonTranscoder::new::<F>(schema, ty, handlers) else {
        assert!(slow.is_err(), "{name}: the type is refused but pssz_to_json accepts the value");
        return;
    };
    let fast = transcoder.to_json(bytes);
    tally.values += 1;
    tally.all_direct += usize::from(transcoder.nodes().1 == 0);
    match slow {
        Ok((text, false)) => {
            assert_eq!(fast.as_deref().ok(), Some(text.as_str()), "{name} ({}): text differs", F::NAME);
            tally.same_text += 1;
        }
        Ok((_, true)) | Err(_) => {
            assert!(fast.is_err(), "{name} ({}): accepted {:?} where pssz_to_json does not", F::NAME, fast);
            tally.both_reject += 1;
        }
    }
    // Appending leaves what was there, and an error restores the length.
    let mut out = b"keep".to_vec();
    let appended = transcoder.transcode(bytes, &mut out);
    assert!(out.starts_with(b"keep"));
    assert_eq!(appended.is_ok(), out.len() > 4 || fast.as_deref() == Ok(""), "{name}");
}

#[test]
fn the_corpus_transcodes_to_the_text_of_pssz_to_json() {
    let (schema, corpus) = corpus();
    let mut tally = Tally { values: 0, same_text: 0, both_reject: 0, all_direct: 0 };
    for vector in corpus.vectors.iter().filter(|v| v.format == "auto") {
        if !corpus.types.iter().any(|t| t.id == vector.r#type && t.ir) {
            continue;
        }
        let ty = AnyType::named(&vector.r#type);
        let bytes = unhex(&vector.hex);
        agree::<IJson>(&vector.name, &schema, &ty, None, &bytes, &mut tally);
        agree::<Json>(&vector.name, &schema, &ty, None, &bytes, &mut tally);
    }
    println!(
        "corpus: {} values, {} same text, {} rejected by both, {} through direct nodes only",
        tally.values, tally.same_text, tally.both_reject, tally.all_direct
    );
    assert!(tally.same_text > 1000 && tally.both_reject > 100 && tally.all_direct > 500);
}

#[test]
fn mutated_bytes_never_panic_and_never_disagree() {
    let (schema, corpus) = corpus();
    let mut tally = Tally { values: 0, same_text: 0, both_reject: 0, all_direct: 0 };
    let mut seed = 0x9e37_79b9_7f4a_7c15u64;
    let mut next = move || {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed
    };
    for vector in corpus.vectors.iter().filter(|v| v.format == "auto").step_by(3) {
        if !corpus.types.iter().any(|t| t.id == vector.r#type && t.ir) {
            continue;
        }
        let ty = AnyType::named(&vector.r#type);
        let good = unhex(&vector.hex);
        for cut in 0..good.len().min(24) {
            agree::<IJson>(&vector.name, &schema, &ty, None, &good[..cut], &mut tally);
        }
        for _ in 0..24 {
            if good.is_empty() {
                break;
            }
            let mut bad = good.clone();
            let at = (next() % bad.len() as u64) as usize;
            bad[at] ^= 1 << (next() % 8);
            agree::<IJson>(&vector.name, &schema, &ty, None, &bad, &mut tally);
        }
    }
    println!(
        "mutations: {} values, {} same text, {} rejected by both",
        tally.values, tally.same_text, tally.both_reject
    );
    assert!(tally.both_reject > 1000);
}

mod reported {
    use super::*;
    use psio::pssz::schema_ir::{self, AnyValue as V, Member};

    fn int(bits: u32, signed: bool) -> AnyType {
        AnyType::new(V::Int(schema_ir::Int { bits, isSigned: signed }))
    }
    fn custom(inner: AnyType, id: &str) -> AnyType {
        AnyType::new(V::Custom(schema_ir::Custom { r#type: Box::new(inner), id: id.into() }))
    }
    fn members(list: Vec<(&str, AnyType)>) -> Vec<Member> {
        list.into_iter().map(|(name, ty)| Member { name: name.into(), r#type: Box::new(ty), attributes: vec![] }).collect()
    }
    fn object(list: Vec<(&str, AnyType)>) -> AnyType {
        AnyType::new(V::Object(schema_ir::Object { members: members(list), attributes: vec![] }))
    }
    fn fixed(list: Vec<(&str, AnyType)>) -> AnyType {
        AnyType::new(V::Struct(schema_ir::Struct { members: members(list), attributes: vec![] }))
    }
    fn array(inner: AnyType, len: u64) -> AnyType {
        AnyType::new(V::Array(schema_ir::Array { r#type: Box::new(inner), len }))
    }

    /// Every byte string of up to `most` bytes over a few byte values.
    fn all_bytes(most: usize) -> Vec<Vec<u8>> {
        let alphabet = [0u8, 1, 2, 3, 4, 0x80, 0xff];
        let mut out = vec![vec![]];
        let mut last = vec![vec![]];
        for _ in 0..most {
            let mut next = Vec::new();
            for prefix in &last {
                for byte in alphabet {
                    let mut bytes: Vec<u8> = prefix.clone();
                    bytes.push(byte);
                    next.push(bytes);
                }
            }
            out.extend(next.iter().cloned());
            last = next;
        }
        out
    }

    /// A text handler does not make its wire type's invalid bytes valid: a
    /// bool under one is still 0 or 1.
    #[test]
    fn a_text_handler_over_a_bool_still_checks_the_bool() {
        let schema = Schema::default();
        let bool_ty = || custom(int(1, false), "bool");
        let mut handlers = CustomHandlers::new();
        handlers.add("flag", |bytes: &[u8]| Ok(format!("flag {}", bytes[0])), |_| Ok(vec![0]));
        handlers.add("pair", |bytes: &[u8]| Ok(format!("pair {bytes:?}")), |_| Ok(vec![0, 0, 0]));
        let mut tally = Tally { values: 0, same_text: 0, both_reject: 0, all_direct: 0 };
        let types = [
            custom(bool_ty(), "flag"),
            object(vec![("a", custom(bool_ty(), "flag")), ("b", int(8, false))]),
            custom(fixed(vec![("n", int(16, false)), ("on", bool_ty())]), "pair"),
            custom(array(bool_ty(), 3), "pair"),
        ];
        for ty in &types {
            for bytes in all_bytes(4) {
                agree::<IJson>("a text handler over a bool", &schema, ty, Some(&handlers), &bytes, &mut tally);
                agree::<Json>("a text handler over a bool", &schema, ty, Some(&handlers), &bytes, &mut tally);
            }
        }
        assert!(tally.same_text > 0 && tally.both_reject > 0);
        // The reported case.
        let ty = &types[0];
        assert!(pssz_to_json_with::<IJson>(&schema, ty, &[2], &handlers).is_err());
        assert!(JsonTranscoder::new::<IJson>(&schema, ty, Some(&handlers)).unwrap().to_json(&[2]).is_err());
    }

    /// A required field may have no bytes: a record without members, a
    /// zero-length array. It is there all the same.
    #[test]
    fn a_required_field_of_no_bytes_is_written() {
        let schema = Schema::default();
        let empty = || fixed(vec![]);
        let mut tally = Tally { values: 0, same_text: 0, both_reject: 0, all_direct: 0 };
        let types = [
            object(vec![("empty", empty())]),
            object(vec![("a", int(8, false)), ("empty", empty())]),
            object(vec![("empty", empty()), ("a", int(8, false))]),
            object(vec![("empty", empty()), ("more", empty()), ("text", AnyType::new(V::Option(schema_ir::Optional { r#type: Box::new(int(8, false)) })))]),
            object(vec![("none", array(int(32, false), 0))]),
            object(vec![("text", AnyType::new(V::Option(schema_ir::Optional { r#type: Box::new(int(8, false)) }))), ("empty", empty())]),
            object(vec![("empty", empty()), ("list", AnyType::new(V::List(schema_ir::List { r#type: Box::new(int(8, false)) })))]),
            fixed(vec![("empty", empty()), ("a", int(8, false))]),
            object(vec![("inner", object(vec![("empty", empty())]))]),
        ];
        for ty in &types {
            for bytes in all_bytes(4) {
                agree::<IJson>("a field of no bytes", &schema, ty, None, &bytes, &mut tally);
            }
        }
        assert!(tally.same_text > 0 && tally.both_reject > 0);
        // The reported case: the record's header says no fixed bytes were written.
        let (text, unknown) = pssz_to_json::<IJson>(&schema, &types[0], &[0]).unwrap();
        assert_eq!((text.as_str(), unknown), (r#"{"empty":{}}"#, false));
        assert_eq!(JsonTranscoder::new::<IJson>(&schema, &types[0], None).unwrap().to_json(&[0]).unwrap(), r#"{"empty":{}}"#);
    }
}
