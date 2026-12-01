//! A view of a stored row as a field's value: the selected fields are copied
//! from the row, which is not decoded, and a selection of the whole record
//! copies the row. The answers are those of the same query over the decoded
//! values.

use psio::graphql::{execute, schema_of, GqlSchema, Query, Variables};
use psio::{GraphqlObject, Pssz, PsszPack, PsszUnpack, PsszView, ToPsszSchema};

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, PsszView, ToPsszSchema, GraphqlObject)]
#[graphql(view)]
struct Tag {
    label: String,
    weight: u16,
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, PsszView, ToPsszSchema, GraphqlObject)]
#[graphql(view, complex)]
struct Row {
    id: u64,
    name: String,
    small: u8,
    tags: Vec<Tag>,
    numbers: Vec<u32>,
    main: Tag,
    ratio: f64,
    note: Option<String>,
    extra: Option<Tag>,
}

#[psio::graphql_object(complex)]
impl Row {
    /// A computed field: through a view, the row is decoded for it.
    fn shout(&self, times: u32) -> String {
        self.name.to_uppercase().repeat(times as usize)
    }
}

/// A later version of `Tag`'s row: one more field at the end.
#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, PsszView, ToPsszSchema)]
struct TagV2 {
    label: String,
    weight: u16,
    added: Option<u32>,
}

fn row(i: u64) -> Row {
    Row {
        id: 1000 + i,
        name: format!("row {i}"),
        small: i as u8,
        tags: (0..i % 3).map(|t| Tag { label: format!("t{t}"), weight: t as u16 }).collect(),
        numbers: (0..i as u32 % 4).collect(),
        main: Tag { label: "main".into(), weight: 7 },
        ratio: if i == 3 { f64::NAN } else { i as f64 / 2.0 },
        note: (i % 2 == 0).then(|| format!("note {i}")),
        extra: (i % 3 == 0).then(|| Tag { label: "x".into(), weight: i as u16 }),
    }
}

/// The rows as values.
struct Decoded {
    rows: Vec<Row>,
}
#[psio::graphql_object(name = "Query")]
impl Decoded {
    fn rows(&self) -> &Vec<Row> {
        &self.rows
    }
    fn row(&self, at: u32) -> Option<&Row> {
        self.rows.get(at as usize)
    }
    fn tag(&self) -> Tag {
        Tag { label: "later".into(), weight: 9 }
    }
}

/// The rows as stored bytes.
struct Stored {
    rows: Vec<Vec<u8>>,
    tag_v2: Vec<u8>,
}
#[psio::graphql_object(name = "Query")]
impl Stored {
    fn rows(&self) -> Vec<PsszView<'_, Row>> {
        self.rows.iter().map(|bytes| PsszView::trusted(bytes)).collect()
    }
    fn row(&self, at: u32) -> Option<PsszView<'_, Row>> {
        self.rows.get(at as usize).map(|bytes| PsszView::trusted(bytes))
    }
    /// A row written by a later version of the type.
    fn tag(&self) -> PsszView<'_, Tag> {
        PsszView::trusted(&self.tag_v2)
    }
}

fn both() -> (Decoded, Stored) {
    let rows: Vec<Row> = (0..7).map(row).collect();
    let stored = rows.iter().map(|r| psio::pssz::encode::<Pssz, Row>(r)).collect();
    let tag_v2 = psio::pssz::encode::<Pssz, TagV2>(&TagV2 { label: "later".into(), weight: 9, added: Some(5) });
    (Decoded { rows }, Stored { rows: stored, tag_v2 })
}

fn answer<R: psio::graphql::Object>(root: &R, schema: &GqlSchema, text: &str) -> (Vec<u8>, String) {
    let query = Query::new(schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"));
    let reply = psio::graphql::respond(root, &query.pql, &psio::graphql::Limits::default());
    let json = query.response_json(schema, None, &reply).unwrap_or_else(|e| panic!("{text}: {e}"));
    (reply, json)
}

const ALL: &str = "id name small tags { label weight } numbers main { label weight } ratio note extra { label weight }";

#[test]
fn views_answer_as_the_decoded_values_do() {
    let (decoded, stored) = both();
    let (schema_d, schema_s) = (schema_of::<Decoded>().unwrap(), schema_of::<Stored>().unwrap());
    // One schema but for what the fields are made of.
    let names = |s: &GqlSchema| s.objects.iter().map(|o| o.name.clone()).collect::<Vec<_>>();
    assert_eq!(names(&schema_d), names(&schema_s));
    for text in [
        format!("{{ rows {{ {ALL} }} }}"),
        "{ rows { name id } }".to_string(),
        "{ rows { note extra { weight } } }".to_string(),
        "{ rows { tags { weight } numbers ratio } }".to_string(),
        "{ rows { main { label } shout(times: 2) small } }".to_string(),
        format!("{{ a: row(at: 3) {{ {ALL} }} b: row(at: 99) {{ id }} c: row(at: 0) {{ extra {{ label }} note }} }}"),
        "{ rows { __typename id main { __typename weight } } }".to_string(),
        "{ tag { label weight } }".to_string(),
        "{ tag { weight } }".to_string(),
    ] {
        let (bytes_d, json_d) = answer(&decoded, &schema_d, &text);
        let (bytes_s, json_s) = answer(&stored, &schema_s, &text);
        assert_eq!(json_s, json_d, "{text}");
        assert_eq!(bytes_s, bytes_d, "{text}: the same answer bytes");
    }
}

#[test]
fn a_whole_record_is_the_stored_row() {
    let (_, stored) = both();
    let schema = schema_of::<Stored>().unwrap();
    // Row 1 has no value that needs a look (its float is finite either way,
    // but a float is never copied blind): the tags of each row are whole
    // records, and they are in the answer exactly as stored.
    let query = Query::new(&schema, "{ row(at: 2) { tags { label weight } main { label weight } } }", None, &Variables::new(), None).unwrap();
    let mut out = Vec::new();
    execute(&stored, &query.pql, &mut out).unwrap();
    let main = psio::pssz::encode::<Pssz, Tag>(&Tag { label: "main".into(), weight: 7 });
    assert!(out.windows(main.len()).any(|w| w == main.as_slice()));

    // A row with a field its type does not list is not copied whole: the
    // answer has the fields the query selects and nothing else.
    let (reply, json) = answer(&stored, &schema, "{ tag { label weight } }");
    assert_eq!(json, r#"{"data":{"tag":{"label":"later","weight":9}}}"#);
    assert!(!reply.windows(stored.tag_v2.len()).any(|w| w == stored.tag_v2.as_slice()));
}

#[test]
fn a_stored_float_without_text_is_a_field_error() {
    let (decoded, stored) = both();
    let (schema_d, schema_s) = (schema_of::<Decoded>().unwrap(), schema_of::<Stored>().unwrap());
    let text = "{ row(at: 3) { id ratio } rows { id } }";
    let (_, json_d) = answer(&decoded, &schema_d, text);
    let (_, json_s) = answer(&stored, &schema_s, text);
    assert_eq!(json_s, json_d);
    assert!(json_s.starts_with(r#"{"data":{"row":null,"rows":[{"id":1000},"#), "{json_s}");
    assert!(json_s.contains("non-finite float has no JSON text"));
}

#[test]
fn a_malformed_stored_row_is_refused_not_trusted() {
    let (_, mut stored) = both();
    let schema = schema_of::<Stored>().unwrap();
    let query =
        Query::new(&schema, &format!("{{ rows {{ {ALL} }} }}"), None, &Variables::new(), None).unwrap();
    let partial = Query::new(&schema, "{ rows { name tags { label } note } }", None, &Variables::new(), None).unwrap();
    let good = stored.rows[5].clone();
    let mut seed = 0x1234_5678_9abc_def1u64;
    let mut refused = 0;
    for _ in 0..4000 {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        let mut bad = good.clone();
        let at = (seed % bad.len() as u64) as usize;
        bad[at] ^= 1 << ((seed >> 32) % 8);
        if seed % 5 == 0 {
            bad.truncate(at);
        }
        stored.rows[5] = bad;
        for q in [&query, &partial] {
            let mut out = Vec::new();
            // Whatever the row holds: an answer or a refusal, never a panic.
            refused += usize::from(execute(&stored, &q.pql, &mut out).is_err());
        }
    }
    assert!(refused > 100, "{refused}");
}

/// Timings, not a check:
/// `cargo test --release -p psio --test graphql_views -- --ignored --nocapture`
#[test]
#[ignore]
fn timings() {
    fn ns_per_call(mut f: impl FnMut()) -> f64 {
        let mut best = f64::MAX;
        for _ in 0..5 {
            let mut iterations = 1u64;
            loop {
                let start = std::time::Instant::now();
                for _ in 0..iterations {
                    f();
                }
                let ns = start.elapsed().as_nanos() as f64;
                if ns > 5e7 {
                    best = best.min(ns / iterations as f64);
                    break;
                }
                iterations *= 4;
            }
        }
        best
    }
    // 500 rows of two fixed-size-free records each; no float, so a whole
    // row can be copied.
    #[derive(Clone, PsszPack, PsszUnpack, PsszView, ToPsszSchema, GraphqlObject)]
    #[graphql(view)]
    struct Item {
        id: u64,
        name: String,
        owner: String,
        tags: Vec<Tag>,
        count: u32,
        note: Option<String>,
    }
    struct Values(Vec<Item>);
    #[psio::graphql_object(name = "Query")]
    impl Values {
        fn items(&self) -> &Vec<Item> {
            &self.0
        }
    }
    struct Rows(Vec<Vec<u8>>);
    #[psio::graphql_object(name = "Query")]
    impl Rows {
        fn items(&self) -> Vec<PsszView<'_, Item>> {
            self.0.iter().map(|b| PsszView::trusted(b)).collect()
        }
        /// What a service without views does: decode each row.
        fn decoded(&self) -> Vec<Item> {
            self.0.iter().map(|b| psio::pssz::decode_strict::<Pssz, Item>(b).unwrap()).collect()
        }
    }
    let items: Vec<Item> = (0..500u64)
        .map(|i| Item {
            id: i,
            name: format!("item number {i}"),
            owner: format!("owner{}", i % 17),
            tags: (0..3).map(|t| Tag { label: format!("tag{t}"), weight: t }).collect(),
            count: i as u32 * 3,
            note: (i % 2 == 0).then(|| "a note about this item".to_string()),
        })
        .collect();
    let rows = Rows(items.iter().map(|i| psio::pssz::encode::<Pssz, Item>(i)).collect());
    let values = Values(items);
    let (schema_v, schema_r) = (schema_of::<Values>().unwrap(), schema_of::<Rows>().unwrap());
    println!("{:<34} | {:>12} {:>14} {:>12} | {:>8}", "500 rows", "from values", "decode rows", "from views", "bytes");
    for (name, fields) in [
        ("every field (rows copied whole)", "id name owner tags { label weight } count note"),
        ("three fields", "id name count"),
        ("one nested list", "tags { label }"),
    ] {
        let q_values = Query::new(&schema_v, &format!("{{ items {{ {fields} }} }}"), None, &Variables::new(), None).unwrap();
        let q_views = Query::new(&schema_r, &format!("{{ items {{ {fields} }} }}"), None, &Variables::new(), None).unwrap();
        let q_decode = Query::new(&schema_r, &format!("{{ decoded {{ {fields} }} }}"), None, &Variables::new(), None).unwrap();
        let mut out = Vec::new();
        let mut time = |root: &dyn Fn(&mut Vec<u8>)| {
            ns_per_call(|| {
                out.clear();
                root(&mut out);
            })
        };
        let from_values = time(&|out| drop(execute(&values, &q_values.pql, out).unwrap()));
        let decode = time(&|out| drop(execute(&rows, &q_decode.pql, out).unwrap()));
        let from_views = time(&|out| drop(execute(&rows, &q_views.pql, out).unwrap()));
        let mut bytes = Vec::new();
        execute(&rows, &q_views.pql, &mut bytes).unwrap();
        println!("{:<34} | {:>9.0} ns {:>11.0} ns {:>9.0} ns | {:>8}", name, from_values, decode, from_views, bytes.len());
    }
}

/// A plain row with a float: a float that is not finite has no text, so
/// such a row is never copied whole, however it is selected.
#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, PsszView, ToPsszSchema, GraphqlObject)]
#[graphql(view)]
struct Reading {
    at: u32,
    value: Option<f64>,
    scale: f32,
}

struct DecodedReadings(Vec<Reading>);
#[psio::graphql_object(name = "Query")]
impl DecodedReadings {
    fn readings(&self) -> &Vec<Reading> {
        &self.0
    }
}

struct StoredReadings(Vec<Vec<u8>>);
#[psio::graphql_object(name = "Query")]
impl StoredReadings {
    fn readings(&self) -> Vec<PsszView<'_, Reading>> {
        self.0.iter().map(|bytes| PsszView::trusted(bytes)).collect()
    }
}

#[test]
fn a_whole_record_with_a_float_is_still_looked_at() {
    let rows = vec![
        Reading { at: 1, value: Some(0.5), scale: 2.0 },
        Reading { at: 2, value: Some(f64::NAN), scale: 1.0 },
        Reading { at: 3, value: None, scale: f32::INFINITY },
    ];
    let stored = StoredReadings(rows.iter().map(|r| psio::pssz::encode::<Pssz, Reading>(r)).collect());
    let decoded = DecodedReadings(rows);
    let (schema_d, schema_s) = (schema_of::<DecodedReadings>().unwrap(), schema_of::<StoredReadings>().unwrap());
    for text in ["{ readings { at value scale } }", "{ readings { at value } }", "{ readings { scale } }"] {
        let (bytes_d, json_d) = answer(&decoded, &schema_d, text);
        let (bytes_s, json_s) = answer(&stored, &schema_s, text);
        assert_eq!(json_s, json_d, "{text}");
        assert_eq!(bytes_s, bytes_d, "{text}: the same answer bytes");
    }
}
