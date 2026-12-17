//! Bytes beside the text (gofractally/psio#32, item 7): the schema-driven
//! JSON reader takes the buffers of a type's bytes nodes from a source the
//! caller supplies, and the writer hands them to a sink, so that a host
//! that carries a call's byte buffers BESIDE its JSON never turns them into
//! hex and back.
//!
//! The faults these catch: byte content in the text although a sink was
//! given (or read from the text although a source was), buffers handed out
//! in another order than the text has their nodes, a buffer past its bound
//! accepted, and the plain entry points changed by the addition.

use psio::pssz::{BoundedList, Pssz};
use psio::pssz_dynamic::json::{
    json_to_pssz, json_to_pssz_beside, json_to_value_beside, pssz_to_json, pssz_to_json_beside, value_to_json_beside, BytesSource,
    BYTES_IN_TEXT,
};
use psio::pssz::schema_ir::{schema_for, AnyType};
use psio::pssz::PsszError;
use psio::{IJson, Json, PsszPack, PsszUnpack, ToPsszSchema as DeriveSchema};

/// Two bytes members, a nested list of bytes, an optional bytes; and
/// beside them what is not bytes and must stay in the text.
#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, DeriveSchema)]
struct Upload {
    name: String,
    image: Vec<u8>,
    count: u32,
    thumb: BoundedList<u8, 4>,
    parts: Vec<Vec<Vec<u8>>>,
    extra: Option<Vec<u8>>,
    /// Not bytes: a list of numbers that are not unsigned bytes.
    levels: Vec<u16>,
    hash: [u8; 4],
}

fn schema() -> (psio::pssz::schema_ir::Schema, AnyType) {
    schema_for::<Upload>().unwrap()
}

fn upload(extra: Option<Vec<u8>>) -> Upload {
    Upload {
        name: "cafe".into(),
        image: vec![0xca, 0xfe, 0xba, 0xbe, 0xde, 0xad],
        count: 7,
        thumb: BoundedList(vec![0xab, 0xcd]),
        parts: vec![vec![vec![0x11, 0x22], vec![]], vec![], vec![vec![0x33]]],
        extra,
        levels: vec![1, 0xbeef],
        hash: [0xf0, 0x0d, 0xfa, 0xce],
    }
}

/// The buffers of `upload(extra)`, in the order the text has their nodes.
fn buffers(extra: Option<Vec<u8>>) -> Vec<Vec<u8>> {
    let mut out = vec![vec![0xca, 0xfe, 0xba, 0xbe, 0xde, 0xad], vec![0xab, 0xcd], vec![0x11, 0x22], vec![], vec![0x33]];
    out.extend(extra);
    out.push(vec![0xf0, 0x0d, 0xfa, 0xce]);
    out
}

/// A source over buffers, which says how it was used.
struct Beside {
    buffers: Vec<Vec<u8>>,
    asked: Vec<usize>,
}
impl BytesSource for Beside {
    fn bytes(&mut self, index: usize) -> Result<Vec<u8>, PsszError> {
        self.asked.push(index);
        self.buffers.get(index).cloned().ok_or(PsszError::new("no such byte value came with the call"))
    }
}

#[test]
fn bytes_are_written_beside_the_text_and_read_from_beside_it() {
    let (schema, root) = schema();
    for extra in [Some(vec![0x99, 0x88]), Some(Vec::new()), None] {
        let value = upload(extra.clone());
        let packed = psio::pssz::encode::<Pssz, _>(&value);

        // Writing: every bytes node's buffer goes to the sink, in order.
        let mut sink: Vec<Vec<u8>> = Vec::new();
        let (text, unknown) = pssz_to_json_beside::<IJson>(&schema, &root, &packed, None, &mut sink).unwrap();
        assert!(!unknown);
        assert_eq!(sink, buffers(extra.clone()));
        // The text holds no byte content: every bytes node is the placeholder.
        let placeholder_extra = if extra.is_some() { r#""""# } else { "null" };
        assert_eq!(
            text,
            format!(
                r#"{{"name":"cafe","image":"","count":7,"thumb":"","parts":[["",""],[],[""]],"extra":{placeholder_extra},"levels":[1,48879],"hash":""}}"#
            )
        );
        for digits in ["cafe", "babe", "dead", "abcd", "1122", "9988", "f00d", "face"] {
            // ("cafe" is the name, which is text and stays.)
            let expected = usize::from(digits == "cafe");
            assert_eq!(text.to_lowercase().matches(digits).count(), expected, "{digits} in {text}");
        }
        // What is not bytes is where it was.
        assert!(text.contains(r#""levels":[1,48879]"#) && text.contains(r#""count":7"#));

        // Reading: the same text and the buffers beside it are the value.
        let mut source = Beside { buffers: sink.clone(), asked: Vec::new() };
        let (again, met) = json_to_pssz_beside::<IJson>(&schema, &root, text.as_bytes(), None, &mut source).unwrap();
        assert_eq!(again, packed);
        assert_eq!(met, sink.len());
        assert_eq!(source.asked, (0..sink.len()).collect::<Vec<_>>(), "each node asks once, in the order of the text");
        assert_eq!(psio::pssz::decode_strict::<Pssz, Upload>(&again).unwrap(), value);

        // The other JSON form: an empty array is its placeholder.
        let mut sink_json: Vec<Vec<u8>> = Vec::new();
        let (plain, _) = pssz_to_json_beside::<Json>(&schema, &root, &packed, None, &mut sink_json).unwrap();
        assert_eq!(sink_json, sink);
        assert!(plain.contains(r#""image":[]"#) && plain.contains(r#""parts":[[[],[]],[],[[]]]"#), "{plain}");
        let mut source = Beside { buffers: sink_json, asked: Vec::new() };
        assert_eq!(json_to_pssz_beside::<Json>(&schema, &root, plain.as_bytes(), None, &mut source).unwrap().0, packed);

        // A closure is a source, and a sink.
        let (decoded, _) =
            json_to_value_beside::<IJson>(&schema, &root, text.as_bytes(), None, &mut |n: usize| Ok(sink[n].clone())).unwrap();
        let mut lengths = Vec::new();
        let text_again = value_to_json_beside::<IJson>(&schema, &root, &decoded, None, &mut |n: usize, bytes: &[u8]| {
            lengths.push((n, bytes.len()));
            Ok(())
        })
        .unwrap();
        assert_eq!(text_again, text);
        assert_eq!(lengths.len(), sink.len());
    }
}

#[test]
fn what_the_text_and_the_buffers_may_not_do() {
    let (schema, root) = schema();
    let value = upload(Some(vec![1]));
    let packed = psio::pssz::encode::<Pssz, _>(&value);
    let mut sink: Vec<Vec<u8>> = Vec::new();
    let (text, _) = pssz_to_json_beside::<IJson>(&schema, &root, &packed, None, &mut sink).unwrap();
    let read = |text: &str, buffers: Vec<Vec<u8>>| {
        let mut source = Beside { buffers, asked: Vec::new() };
        json_to_pssz_beside::<IJson>(&schema, &root, text.as_bytes(), None, &mut source).map_err(|e| e.to_string())
    };
    assert!(read(&text, sink.clone()).is_ok());

    // Byte content in the text where the bytes are beside it: refused, not
    // preferred and not ignored.
    let with_content = text.replacen(r#""image":"""#, r#""image":"cafe""#, 1);
    assert!(read(&with_content, sink.clone()).unwrap_err().contains(BYTES_IN_TEXT));
    let with_array = text.replacen(r#""image":"""#, r#""image":[1]"#, 1);
    assert!(read(&with_array, sink.clone()).is_err());
    // A buffer the call did not bring: the source's own words.
    assert!(read(&text, sink[..3].to_vec()).unwrap_err().contains("no such byte value came with the call"));
    // A buffer past the bound of its node, and one of the wrong length for an array.
    let mut long = sink.clone();
    long[1] = vec![0; 5];
    assert!(read(&text, long).unwrap_err().contains("exceeds its bound"));
    let mut short = sink.clone();
    *short.last_mut().unwrap() = vec![0; 3];
    assert!(read(&text, short).unwrap_err().contains("wrong length"));
    // A caller learns how many buffers the text asked for: one too many is its to refuse.
    let mut more = sink.clone();
    more.push(vec![9]);
    assert_eq!(read(&text, more).unwrap().1, sink.len());
    // A sink that refuses stops the write, in its words.
    let refused = pssz_to_json_beside::<IJson>(&schema, &root, &packed, None, &mut |n: usize, _: &[u8]| {
        if n == 2 { Err(PsszError::new("too many byte values")) } else { Ok(()) }
    });
    assert!(refused.unwrap_err().to_string().contains("too many byte values"));
}

#[test]
fn without_a_source_or_a_sink_nothing_changed() {
    let (schema, root) = schema();
    let value = upload(Some(vec![0x99, 0x88]));
    let packed = psio::pssz::encode::<Pssz, _>(&value);
    // The plain text: hex under I-JSON, numbers under JSON, as before.
    let (text, _) = pssz_to_json::<IJson>(&schema, &root, &packed).unwrap();
    assert_eq!(
        text,
        r#"{"name":"cafe","image":"CAFEBABEDEAD","count":7,"thumb":"ABCD","parts":[["1122",""],[],["33"]],"extra":"9988","levels":[1,48879],"hash":"F00DFACE"}"#
    );
    assert_eq!(json_to_pssz::<IJson>(&schema, &root, text.as_bytes()).unwrap(), packed);
    let (plain, _) = pssz_to_json::<Json>(&schema, &root, &packed).unwrap();
    assert!(plain.contains(r#""thumb":[171,205]"#));
    assert_eq!(json_to_pssz::<Json>(&schema, &root, plain.as_bytes()).unwrap(), packed);
    // The placeholder text is, to the plain reader, a value with empty
    // bytes (and an array of the wrong length): nothing special.
    let mut sink: Vec<Vec<u8>> = Vec::new();
    let (beside, _) = pssz_to_json_beside::<IJson>(&schema, &root, &packed, None, &mut sink).unwrap();
    assert!(json_to_pssz::<IJson>(&schema, &root, beside.as_bytes()).unwrap_err().to_string().contains("wrong length"));
}
