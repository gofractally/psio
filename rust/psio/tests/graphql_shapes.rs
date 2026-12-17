//! Tuples, maps, sets and ids, as C++ `psio::graphql` has them.
//!
//! * a tuple of one type is a list, any other the object `Tuple_<A>_<B>`
//!   with the fields `_0`, `_1`, …;
//! * a map is the list of its entries (each such a tuple), a set a list;
//! * `#[graphql(id)]` is the scalar `ID`: a string, an integer as its digits.
//!
//! The second half is the same model as `shp` in
//! cpp/tests/graphql_pql_fixture.hpp, checked against what the C++ library
//! published and answered for it (`fixtures/pql_cpp_shapes_*`).

use psio::graphql::service::{request, Published};
use psio::graphql::{execute, respond, schema_of, FieldType, GqlSchema, Limits, Query, Variables};
use psio::{GraphqlObject, PsszPack, PsszUnpack, PsszView, ToPsszSchema};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};

/// A field's type as GraphQL writes it, through the schema's indices.
fn type_text(schema: &GqlSchema, ty: &FieldType) -> String {
    fn inner(schema: &GqlSchema, ty: &FieldType) -> String {
        match ty {
            FieldType::Option(value) => inner(schema, value).trim_end_matches('!').to_string(),
            other => format!("{}!", bare(schema, other)),
        }
    }
    fn bare(schema: &GqlSchema, ty: &FieldType) -> String {
        match ty {
            FieldType::Leaf { name, .. } => name.clone(),
            FieldType::Object(index) => schema.objects[*index as usize].name.clone(),
            FieldType::Union(index) => schema.unions[*index as usize].name.clone(),
            FieldType::List(element) => format!("[{}]", inner(schema, element)),
            FieldType::Option(_) => unreachable!("an optional of an optional"),
        }
    }
    inner(schema, ty)
}

/// `name: Type` of every field of the object type `name`, by slot.
fn fields(schema: &GqlSchema, name: &str) -> Vec<String> {
    let object = schema.objects.iter().find(|o| o.name == name).unwrap_or_else(|| panic!("no type {name}"));
    object
        .slots
        .iter()
        .map(|slot| match slot {
            Some(field) => format!("{}: {}", field.name, type_text(schema, &field.ty)),
            None => String::from("-"),
        })
        .collect()
}

/// Compiles and runs `text`, and returns the JSON data. Checks on the way
/// that both readers agree and that the bytes are valid for the response type.
fn data<R: psio::graphql::Object>(schema: &GqlSchema, root: &R, text: &str) -> String {
    let query = Query::new(schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"));
    let mut wire = Vec::new();
    let errors = execute(root, &query.pql, &mut wire).unwrap_or_else(|e| panic!("{text}: {}", e.0));
    assert!(errors.is_empty(), "{text}: {errors:?}");
    let fast = query.reader(schema, None).unwrap().to_json(&wire).unwrap_or_else(|e| panic!("{text}: {e:?}"));
    let slow = psio::pssz::dynamic::json::pssz_to_json::<psio::IJson>(&schema.ir, &query.response, &wire)
        .unwrap_or_else(|e| panic!("{text}: {e:?}"));
    assert_eq!(fast, slow.0, "{text}: the two readers");
    assert!(!slow.1, "{text}: no unknown fields");
    assert_eq!(psio::pssz::dynamic::validate(&schema.ir, &query.response, &wire), Ok(false), "{text}: valid bytes");
    fast
}

// ── Each shape on its own ───────────────────────────────────────────────────

#[derive(Clone, Debug, Default, PartialEq, GraphqlObject)]
struct Point {
    x: i32,
    label: Option<String>,
}

fn point(x: i32) -> Point {
    Point { x, label: (x % 2 == 0).then(|| format!("p{x}")) }
}

/// A generic object: a tuple of two of them is a list only when they are
/// one type.
#[derive(Clone, Debug, GraphqlObject)]
struct Boxed<T> {
    value: T,
}

struct Root;

#[psio::graphql_object(name = "Query")]
impl Root {
    // Tuples of one type: lists.
    fn pair(&self) -> (i32, i32) {
        (-1, 2)
    }
    fn single(&self) -> (String,) {
        (String::from("only"),)
    }
    fn triple(&self) -> (Point, Point, Point) {
        (point(1), point(2), point(3))
    }
    fn texts(&self) -> (String, String, String, String) {
        (String::new(), "a".into(), String::new(), "bcd".into())
    }
    fn borrowed(&self) -> (&'static str, &'static str) {
        ("x", "y")
    }
    fn maybe_pair(&self, present: bool) -> Option<(u8, u8)> {
        present.then_some((7, 8))
    }
    fn nested_pair(&self) -> ((u16, u16), (u16, u16)) {
        ((1, 2), (3, 4))
    }
    fn optional_elements(&self) -> (Option<u32>, Option<u32>, Option<u32>) {
        (Some(1), None, Some(3))
    }
    fn pairs(&self, count: u32) -> Vec<(u64, u64)> {
        (0..u64::from(count)).map(|i| (i, u64::MAX - i)).collect()
    }
    fn same_boxes(&self) -> (Boxed<u32>, Boxed<u32>) {
        (Boxed { value: 1 }, Boxed { value: 2 })
    }

    // Tuples of several types: objects.
    fn entry(&self) -> (u32, String) {
        (5, "five".into())
    }
    fn widths(&self) -> (u8, u32) {
        (1, 2)
    }
    fn mixed(&self) -> (String, Option<u32>, Vec<Point>, (i32, i32)) {
        ("m".into(), None, vec![point(4)], (8, 9))
    }
    fn maybe_entry(&self, present: bool) -> Option<(String, Point)> {
        present.then(|| ("at".into(), point(6)))
    }
    fn entries(&self, count: u32) -> Vec<(u32, Option<Point>)> {
        (0..count).map(|i| (i, (i % 2 == 1).then(|| point(i as i32)))).collect()
    }
    fn inner_tuple(&self) -> (bool, (u32, String)) {
        (true, (1, "one".into()))
    }
    fn other_boxes(&self) -> (Boxed<u32>, Boxed<String>) {
        (Boxed { value: 1 }, Boxed { value: "two".into() })
    }

    // Maps and sets.
    fn counts(&self, count: u32) -> BTreeMap<String, u32> {
        (0..count).rev().map(|i| (format!("k{i}"), i * 10)).collect()
    }
    fn aliases(&self, count: u32) -> BTreeMap<String, String> {
        (0..count).rev().map(|i| (format!("k{i}"), format!("v{i}"))).collect()
    }
    fn points(&self) -> BTreeMap<u32, Point> {
        [(9, point(9)), (2, point(2))].into()
    }
    fn groups(&self) -> BTreeMap<String, Vec<(u32, String)>> {
        [("b".into(), vec![]), ("a".into(), vec![(1, "x".into()), (2, "y".into())])].into()
    }
    fn maybe_counts(&self, present: bool) -> Option<BTreeMap<u32, bool>> {
        present.then(|| [(1, true), (0, false)].into())
    }
    fn hashed(&self) -> HashMap<u32, String> {
        [(3, "three".into())].into()
    }
    fn members(&self, count: u32) -> BTreeSet<u32> {
        (0..count).rev().map(|i| i * 3).collect()
    }
    fn labels(&self) -> BTreeSet<String> {
        ["b".to_string(), String::new(), "a".to_string()].into()
    }
    fn hashed_set(&self) -> HashSet<i64> {
        [-5].into()
    }
    fn set_of_pairs(&self) -> BTreeSet<(u32, u32)> {
        [(2, 1), (1, 9)].into()
    }

    // Ids.
    #[graphql(id)]
    fn number(&self) -> u64 {
        u64::MAX
    }
    #[graphql(id)]
    fn negative(&self) -> i8 {
        -128
    }
    #[graphql(id)]
    fn text(&self, of: String) -> String {
        of
    }
    #[graphql(id)]
    fn maybe_id(&self, present: bool) -> Option<u32> {
        present.then_some(0)
    }
    #[graphql(id)]
    fn maybe_text_id(&self, present: bool) -> Option<&'static str> {
        present.then_some("")
    }
    fn node(&self, parent: Option<u32>) -> Node {
        Node { id: 12, key: "k".into(), parent, name: "n".into(), other: None }
    }
}

#[derive(Clone, Debug, GraphqlObject)]
struct Node {
    #[graphql(id)]
    id: u64,
    #[graphql(id)]
    key: String,
    #[graphql(id)]
    parent: Option<u32>,
    name: String,
    #[pql(id)]
    other: Option<String>,
}

#[test]
fn the_types_the_schema_publishes() {
    let schema = schema_of::<Root>().unwrap();
    assert_eq!(
        fields(&schema, "Query"),
        [
            "pair: [Int!]!",
            "single: [String!]!",
            "triple: [Point!]!",
            "texts: [String!]!",
            "borrowed: [String!]!",
            "maybePair: [Int!]",
            "nestedPair: [[Int!]!]!",
            "optionalElements: [Int]!",
            "pairs: [[UInt64!]!]!",
            "sameBoxes: [IntBoxed!]!",
            "entry: Tuple_Int_String!",
            "widths: Tuple_Int_Int!",
            "mixed: Tuple_String_OptionalInt_PointList_IntList!",
            "maybeEntry: Tuple_String_Point",
            "entries: [Tuple_Int_OptionalPoint!]!",
            "innerTuple: Tuple_Boolean_Tuple_Int_String!",
            "otherBoxes: Tuple_IntBoxed_StringBoxed!",
            "counts: [Tuple_String_Int!]!",
            "aliases: [[String!]!]!",
            "points: [Tuple_Int_Point!]!",
            "groups: [Tuple_String_Tuple_Int_StringList!]!",
            "maybeCounts: [Tuple_Int_Boolean!]",
            "hashed: [Tuple_Int_String!]!",
            "members: [Int!]!",
            "labels: [String!]!",
            "hashedSet: [Int64!]!",
            "setOfPairs: [[Int!]!]!",
            "number: ID!",
            "negative: ID!",
            "text: ID!",
            "maybeId: ID",
            "maybeTextId: ID",
            "node: Node!",
        ]
    );
    assert_eq!(fields(&schema, "Tuple_Int_String"), ["_0: Int!", "_1: String!"]);
    assert_eq!(
        fields(&schema, "Tuple_String_OptionalInt_PointList_IntList"),
        ["_0: String!", "_1: Int", "_2: [Point!]!", "_3: [Int!]!"]
    );
    assert_eq!(fields(&schema, "Tuple_Boolean_Tuple_Int_String"), ["_0: Boolean!", "_1: Tuple_Int_String!"]);
    assert_eq!(fields(&schema, "Node"), ["id: ID!", "key: ID!", "parent: ID", "name: String!", "other: ID"]);
    // An id is a string on the wire, whatever the field holds.
    let node = schema.objects.iter().find(|o| o.name == "Node").unwrap();
    for (slot, optional) in [(0, false), (1, false), (2, true), (4, true)] {
        let leaf = match (&node.slots[slot].as_ref().unwrap().ty, optional) {
            (FieldType::Option(inner), true) => &**inner,
            (ty, false) => ty,
            (ty, true) => panic!("slot {slot}: {ty:?}"),
        };
        assert_eq!(*leaf, FieldType::Leaf { name: "ID".into(), wire: schema.string.clone() }, "slot {slot}");
    }
    // The schema is a value like any other: it survives its own bytes, but
    // for what is said about it (the doc comments above are descriptions),
    // which is not in them.
    assert!(schema.is_described());
    assert_eq!(GqlSchema::from_bytes(&schema.to_bytes().unwrap()).unwrap(), schema.undescribed());
}

#[test]
fn tuples_of_one_type_are_lists() {
    let schema = schema_of::<Root>().unwrap();
    assert_eq!(data(&schema, &Root, "{ pair }"), r#"{"pair":[-1,2]}"#);
    assert_eq!(data(&schema, &Root, "{ single }"), r#"{"single":["only"]}"#);
    assert_eq!(
        data(&schema, &Root, "{ triple { x label } }"),
        r#"{"triple":[{"x":1,"label":null},{"x":2,"label":"p2"},{"x":3,"label":null}]}"#
    );
    assert_eq!(data(&schema, &Root, "{ texts borrowed }"), r#"{"texts":["","a","","bcd"],"borrowed":["x","y"]}"#);
    assert_eq!(
        data(&schema, &Root, "{ a: maybePair(present: true) b: maybePair(present: false) pair }"),
        r#"{"a":[7,8],"b":null,"pair":[-1,2]}"#
    );
    // Absent and last: pruned on the wire, null when read.
    assert_eq!(data(&schema, &Root, "{ pair b: maybePair(present: false) }"), r#"{"pair":[-1,2],"b":null}"#);
    assert_eq!(data(&schema, &Root, "{ nestedPair }"), r#"{"nestedPair":[[1,2],[3,4]]}"#);
    assert_eq!(data(&schema, &Root, "{ optionalElements }"), r#"{"optionalElements":[1,null,3]}"#);
    assert_eq!(
        data(&schema, &Root, "{ pairs(count: 2) none: pairs(count: 0) }"),
        r#"{"pairs":[[0,"18446744073709551615"],[1,"18446744073709551614"]],"none":[]}"#
    );
    assert_eq!(data(&schema, &Root, "{ sameBoxes { value } }"), r#"{"sameBoxes":[{"value":1},{"value":2}]}"#);
    // A list has no fields of its own.
    assert!(Query::new(&schema, "{ pair { _0 } }", None, &Variables::new(), None).is_err());
    assert!(Query::new(&schema, "{ triple }", None, &Variables::new(), None).is_err());
}

#[test]
fn tuples_of_several_types_are_objects() {
    let schema = schema_of::<Root>().unwrap();
    assert_eq!(data(&schema, &Root, "{ entry { _0 _1 } }"), r#"{"entry":{"_0":5,"_1":"five"}}"#);
    assert_eq!(
        data(&schema, &Root, "{ entry { value: _1 __typename key: _0 } }"),
        r#"{"entry":{"value":"five","__typename":"Tuple_Int_String","key":5}}"#
    );
    // Two integers of different widths are two types.
    assert_eq!(data(&schema, &Root, "{ widths { _0 _1 } }"), r#"{"widths":{"_0":1,"_1":2}}"#);
    assert_eq!(
        data(&schema, &Root, "{ mixed { _0 _1 _2 { x label } _3 } }"),
        r#"{"mixed":{"_0":"m","_1":null,"_2":[{"x":4,"label":"p4"}],"_3":[8,9]}}"#
    );
    assert_eq!(data(&schema, &Root, "{ mixed { _3 _1 } }"), r#"{"mixed":{"_3":[8,9],"_1":null}}"#);
    assert_eq!(
        data(&schema, &Root, "{ a: maybeEntry(present: true) { _0 _1 { x } } b: maybeEntry(present: false) { _0 } }"),
        r#"{"a":{"_0":"at","_1":{"x":6}},"b":null}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ entries(count: 3) { _0 _1 { x } } none: entries(count: 0) { _0 } }"),
        r#"{"entries":[{"_0":0,"_1":null},{"_0":1,"_1":{"x":1}},{"_0":2,"_1":null}],"none":[]}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ innerTuple { _0 _1 { _0 _1 } } }"),
        r#"{"innerTuple":{"_0":true,"_1":{"_0":1,"_1":"one"}}}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ otherBoxes { _0 { value } _1 { value } } }"),
        r#"{"otherBoxes":{"_0":{"value":1},"_1":{"value":"two"}}}"#
    );
    // An object needs a selection, and has only its own fields.
    assert!(Query::new(&schema, "{ entry }", None, &Variables::new(), None).is_err());
    assert!(Query::new(&schema, "{ entry { _2 } }", None, &Variables::new(), None).is_err());
}

#[test]
fn maps_are_lists_of_entries_and_sets_are_lists() {
    let schema = schema_of::<Root>().unwrap();
    // In key order, whatever order the entries were inserted in.
    assert_eq!(
        data(&schema, &Root, "{ counts(count: 3) { _0 _1 } }"),
        r#"{"counts":[{"_0":"k0","_1":0},{"_0":"k1","_1":10},{"_0":"k2","_1":20}]}"#
    );
    assert_eq!(data(&schema, &Root, "{ counts(count: 2) { _1 } }"), r#"{"counts":[{"_1":0},{"_1":10}]}"#);
    assert_eq!(data(&schema, &Root, "{ counts(count: 0) { _0 _1 } }"), r#"{"counts":[]}"#);
    // The key and the value of one type: each entry is a list of the two.
    assert_eq!(data(&schema, &Root, "{ aliases(count: 2) }"), r#"{"aliases":[["k0","v0"],["k1","v1"]]}"#);
    assert_eq!(data(&schema, &Root, "{ aliases(count: 0) }"), r#"{"aliases":[]}"#);
    assert_eq!(
        data(&schema, &Root, "{ points { _0 _1 { x label } } }"),
        r#"{"points":[{"_0":2,"_1":{"x":2,"label":"p2"}},{"_0":9,"_1":{"x":9,"label":null}}]}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ groups { _0 _1 { _0 _1 } } }"),
        r#"{"groups":[{"_0":"a","_1":[{"_0":1,"_1":"x"},{"_0":2,"_1":"y"}]},{"_0":"b","_1":[]}]}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ a: maybeCounts(present: true) { _0 _1 } b: maybeCounts(present: false) { _0 } }"),
        r#"{"a":[{"_0":0,"_1":false},{"_0":1,"_1":true}],"b":null}"#
    );
    assert_eq!(data(&schema, &Root, "{ hashed { _0 _1 } }"), r#"{"hashed":[{"_0":3,"_1":"three"}]}"#);
    assert_eq!(
        data(&schema, &Root, "{ members(count: 3) none: members(count: 0) labels hashedSet setOfPairs }"),
        r#"{"members":[0,3,6],"none":[],"labels":["","a","b"],"hashedSet":[-5],"setOfPairs":[[1,9],[2,1]]}"#
    );
}

#[test]
fn ids_are_strings() {
    let schema = schema_of::<Root>().unwrap();
    assert_eq!(
        data(&schema, &Root, r#"{ number negative text(of: "abc") empty: text(of: "") }"#),
        r#"{"number":"18446744073709551615","negative":"-128","text":"abc","empty":""}"#
    );
    // A null id, a present one, and a present one that is the empty string.
    assert_eq!(
        data(
            &schema,
            &Root,
            "{ a: maybeId(present: true) b: maybeId(present: false) c: maybeTextId(present: true) \
             d: maybeTextId(present: false) number }"
        ),
        r#"{"a":"0","b":null,"c":"","d":null,"number":"18446744073709551615"}"#
    );
    // Absent and last: pruned on the wire.
    assert_eq!(data(&schema, &Root, "{ number b: maybeId(present: false) }"), r#"{"number":"18446744073709551615","b":null}"#);
    assert_eq!(
        data(&schema, &Root, "{ node(parent: 3) { id key parent name other } }"),
        r#"{"node":{"id":"12","key":"k","parent":"3","name":"n","other":null}}"#
    );
    assert_eq!(
        data(&schema, &Root, "{ node { other parent name id } }"),
        r#"{"node":{"other":null,"parent":null,"name":"n","id":"12"}}"#
    );
    assert!(Query::new(&schema, "{ number { digits } }", None, &Variables::new(), None).is_err());
}

#[test]
fn an_answer_with_these_shapes_is_read_back() {
    let schema = schema_of::<Root>().unwrap();
    let text = "{ pair entry { _0 _1 } counts(count: 1) { _0 _1 } members(count: 2) number node { id parent } }";
    let query = Query::new(&schema, text, None, &Variables::new(), None).unwrap();
    let answer = respond(&Root, &query.pql, &Limits::default());
    assert_eq!(
        query.response_json(&schema, None, &answer).unwrap(),
        concat!(
            r#"{"data":{"pair":[-1,2],"entry":{"_0":5,"_1":"five"},"counts":[{"_0":"k0","_1":0}],"#,
            r#""members":[0,3],"number":"18446744073709551615","node":{"id":"12","parent":null}}}"#
        )
    );
}

/// A row read through a view: an id is decoded from it, a tuple of one type
/// is a stored list... which a tuple is not, so such a field is not a view
/// field; ids are.
#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack, PsszView, ToPsszSchema, GraphqlObject)]
#[graphql(view)]
struct Row {
    #[graphql(id)]
    id: u64,
    name: String,
    #[graphql(id)]
    parent: Option<u32>,
}

struct Rows {
    bytes: Vec<Vec<u8>>,
}

#[psio::graphql_object(name = "Query")]
impl Rows {
    fn rows(&self) -> Vec<PsszView<'_, Row>> {
        self.bytes.iter().map(|bytes| PsszView::trusted(bytes)).collect()
    }
}

#[test]
fn an_id_of_a_stored_row_is_its_text() {
    let rows = [Row { id: 1 << 40, name: "a".into(), parent: Some(4) }, Row { id: 0, name: String::new(), parent: None }];
    let root = Rows { bytes: rows.iter().map(|row| psio::pssz::encode::<psio::Pssz, Row>(row)).collect() };
    let schema = schema_of::<Rows>().unwrap();
    assert_eq!(fields(&schema, "Row"), ["id: ID!", "name: String!", "parent: ID"]);
    // Every field in order: not the stored record, whose id is eight bytes.
    assert_eq!(
        data(&schema, &root, "{ rows { id name parent } }"),
        r#"{"rows":[{"id":"1099511627776","name":"a","parent":"4"},{"id":"0","name":"","parent":null}]}"#
    );
    assert_eq!(data(&schema, &root, "{ rows { parent id } }"), r#"{"rows":[{"parent":"4","id":"1099511627776"},{"parent":null,"id":"0"}]}"#);
}

// ── The C++ library's model of the same shapes ──────────────────────────────

mod cpp {
    use super::*;

    #[derive(Clone, Debug, Default, GraphqlObject)]
    pub struct Tag {
        pub label: String,
        pub weight: u32,
    }

    #[derive(Clone, Debug, Default, GraphqlObject)]
    pub struct Shapes {
        #[graphql(id)]
        pub id: u64,
        #[graphql(id)]
        pub key: String,
        #[graphql(id)]
        pub serial: i32,
        #[graphql(id)]
        pub parent: Option<u64>,
        pub range: (i32, i32),
        pub names: (String, String),
        pub podium: (Tag, Tag, Tag),
        pub window: Option<(u32, u32)>,
        pub spans: Vec<(u16, u16)>,
        pub aliases: BTreeMap<String, String>,
        pub members: BTreeSet<u32>,
        pub labels: BTreeSet<String>,
        pub entry: (u32, String),
        pub counts: BTreeMap<String, u32>,
        pub tagged: BTreeMap<u32, Tag>,
        pub mixed: Option<(String, Option<u32>, Vec<Tag>)>,
    }

    #[derive(Clone, Debug, GraphqlObject)]
    pub struct Query {
        pub full: Shapes,
        pub bare: Shapes,
        pub all: Vec<Shapes>,
    }

    fn tag(label: &str, weight: u32) -> Tag {
        Tag { label: label.into(), weight }
    }

    pub fn make_query() -> Query {
        let full = Shapes {
            id: u64::MAX,
            key: "k-1".into(),
            serial: -42,
            parent: Some(7),
            range: (-3, 9),
            names: ("first".into(), String::new()),
            podium: (tag("gold", 1), tag("silver", 2), tag("bronze", 3)),
            window: Some((10, 20)),
            spans: vec![(1, 2), (3, 4), (65535, 0)],
            aliases: [("b", "bee"), ("a", "ay"), ("", "empty")].map(|(k, v)| (k.to_string(), v.to_string())).into(),
            members: [30, 10, 20].into(),
            labels: ["y", "x", ""].map(String::from).into(),
            entry: (5, "five".into()),
            counts: [("two".to_string(), 2), ("one".to_string(), 1)].into(),
            tagged: [(9, tag("nine", 90)), (4, tag("four", 40))].into(),
            mixed: Some(("m".into(), None, vec![tag("t", 1)])),
        };
        let bare = Shapes::default();
        let other =
            Shapes { id: 2, parent: None, window: None, mixed: Some(("n".into(), Some(8), vec![])), ..full.clone() };
        Query { full: full.clone(), bare: bare.clone(), all: vec![full, bare, other] }
    }
}

/// The queries both libraries answer. Each names a selection on `Shapes`,
/// asked of `full`, of `bare` and of every element of `all`.
const SELECTIONS: &[&str] = &[
    // Ids.
    "id",
    "id key serial",
    "serial key id __typename",
    "parent",
    "id parent",
    "parent id",
    "key parent serial parent2: parent",
    // Tuples of one type.
    "range",
    "names",
    "range names",
    "podium { label weight }",
    "podium { weight }",
    "podium { __typename label }",
    "window",
    "window id",
    "id window",
    "spans",
    "spans range window",
    // A map of one type, and sets.
    "aliases",
    "members",
    "labels",
    "labels members aliases",
    "aliases key members",
    // Everything above, at once.
    "id key serial parent range names podium { label weight } window spans aliases members labels",
    // Tuples of several types, and maps of them: objects.
    "entry { _0 _1 }",
    "entry { second: _1 __typename }",
    "counts { _0 _1 }",
    "counts { _1 }",
    "tagged { _0 _1 { label weight } }",
    "mixed { _0 _1 _2 { label } }",
    "mixed { _2 { weight label } _1 }",
    "id entry { _0 } range counts { _0 _1 } aliases mixed { _1 } parent",
];

fn fixture(name: &str) -> String {
    format!("{}/tests/fixtures/{name}", env!("CARGO_MANIFEST_DIR"))
}
fn unhex(text: &str) -> Vec<u8> {
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).expect("hex")).collect()
}
fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// A schema without what the two libraries cannot have in common: a field's
/// signature (each hashes the field's type as its own language writes it).
fn without_signatures(mut schema: GqlSchema) -> GqlSchema {
    for field in schema.objects.iter_mut().flat_map(|o| o.slots.iter_mut()).flatten() {
        field.signature = 0;
    }
    schema
}

#[test]
fn the_schema_is_the_one_the_cpp_library_publishes() {
    let theirs = Published::from_bytes(&std::fs::read(fixture("pql_cpp_shapes_schema.bin")).unwrap()).unwrap().schema;
    let ours = schema_of::<cpp::Query>().unwrap();

    // Field for field: a tuple of several types is the same object in both.
    assert_eq!(fields(&theirs, "Query"), fields(&ours, "Query"));
    assert_eq!(fields(&theirs, "Tag"), fields(&ours, "Tag"));
    let their_shapes = fields(&theirs, "Shapes");
    assert_eq!(
        their_shapes,
        [
            "id: ID!",
            "key: ID!",
            "serial: ID!",
            "parent: ID",
            "range: [Int!]!",
            "names: [String!]!",
            "podium: [Tag!]!",
            "window: [Int!]",
            "spans: [[Int!]!]!",
            "aliases: [[String!]!]!",
            "members: [Int!]!",
            "labels: [String!]!",
            "entry: Tuple_Int_String!",
            "counts: [Tuple_String_Int!]!",
            "tagged: [Tuple_Int_Tag!]!",
            "mixed: Tuple_String_OptionalInt_TagList",
        ]
    );
    assert_eq!(their_shapes, fields(&ours, "Shapes"));
    for (name, expected) in [
        ("Tuple_Int_String", &["_0: Int!", "_1: String!"][..]),
        ("Tuple_String_Int", &["_0: String!", "_1: Int!"]),
        ("Tuple_Int_Tag", &["_0: Int!", "_1: Tag!"]),
        ("Tuple_String_OptionalInt_TagList", &["_0: String!", "_1: Int", "_2: [Tag!]!"]),
    ] {
        assert_eq!(fields(&theirs, name), expected, "{name}");
        assert_eq!(fields(&ours, name), expected, "{name}");
    }

    // Without the signatures, the two schemas are the same value — every
    // object in the same place, nothing left out — but for the name each
    // library's wire schema gives the encoding of a string (`utf8` here,
    // `string` there: every schema of the two has that difference).
    let common = without_signatures(ours);
    assert_eq!(common.objects.len(), 7);
    let theirs = without_signatures(theirs);
    assert_eq!(common.objects, theirs.objects);
    assert_eq!(common.unions, theirs.unions);
    assert_eq!((common.query, common.mutation, &common.string), (theirs.query, theirs.mutation, &theirs.string));
    let (our_ir, their_ir) = (format!("{:?}", common.ir), format!("{:?}", theirs.ir));
    assert_eq!(our_ir.matches(r#"id: "utf8""#).count(), 1);
    assert_eq!(our_ir.replace(r#"id: "utf8""#, r#"id: "string""#), their_ir, "the wire types");
}

#[test]
fn the_answers_are_the_ones_the_cpp_library_gives() {
    let theirs = Published::from_bytes(&std::fs::read(fixture("pql_cpp_shapes_schema.bin")).unwrap()).unwrap().schema;
    let ours = schema_of::<cpp::Query>().unwrap();
    let root = cpp::make_query();
    let texts: Vec<String> = SELECTIONS
        .iter()
        .flat_map(|s| [format!("{{ full {{ {s} }} }}"), format!("{{ bare {{ {s} }} }}"), format!("{{ all {{ {s} }} }}")])
        .collect();

    // The requests: compiled against the C++ schema, which has every field.
    let compile = |schema: &GqlSchema, text: &str| Query::new(schema, text, None, &Variables::new(), None);
    let their_queries: Vec<Query> =
        texts.iter().map(|text| compile(&theirs, text).unwrap_or_else(|e| panic!("{text}: {e}"))).collect();
    let cases: String =
        texts.iter().zip(&their_queries).map(|(text, query)| format!("{text}\t{}\n", hex(&request(query).unwrap()))).collect();
    let cases_path = fixture("pql_cpp_shapes_cases.tsv");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(&cases_path, &cases).unwrap();
    }
    assert_eq!(std::fs::read_to_string(&cases_path).expect("the cases fixture"), cases);

    let results_path = fixture("pql_cpp_shapes_results.tsv");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() && !std::path::Path::new(&results_path).exists() {
        return; // the C++ test answers the cases next
    }
    let results = std::fs::read_to_string(results_path).expect("the results the C++ test records");
    let results: Vec<(&str, &str)> = results.lines().map(|line| line.split_once('\t').unwrap()).collect();
    assert_eq!(results.len(), texts.len(), "one result per case");

    let mut same_bytes = 0;
    for ((text, their_query), (their_answer, their_json)) in texts.iter().zip(&their_queries).zip(&results) {
        let our_query = compile(&ours, text).unwrap_or_else(|e| panic!("{text}: {e}"));
        let our_answer = respond(&root, &our_query.pql, &Limits::default());
        let our_json = our_query.response_json(&ours, None, &our_answer).unwrap_or_else(|e| panic!("{text}: {e}"));
        // The response is the one the C++ text engine gives for the text.
        assert_eq!(our_json, *their_json, "{text}");
        // The same query, the same answer, byte for byte; and a client with
        // either schema reads it the same way.
        assert_eq!(our_query.pql, their_query.pql, "{text}: the query");
        assert_eq!(our_answer.first(), Some(&0), "{text}: answered");
        assert_eq!(hex(&our_answer), *their_answer, "{text}: the answer");
        let read =
            their_query.response_json(&theirs, None, &unhex(their_answer)).unwrap_or_else(|e| panic!("{text}: {e}"));
        assert_eq!(read, *their_json, "{text}: the C++ answer, read");
        same_bytes += 1;
    }
    assert_eq!(same_bytes, 96);
}

// ── Field errors in tuples ──────────────────────────────────────────────────
//
// The same model as `terr` in cpp/tests/graphql_pql_tests.cpp, which recorded
// for each text the request its client compiled and the answer its service
// gave (`fixtures/pql_cpp_tuple_errors.tsv`).

struct Errs;

type Maybe = Result<u32, String>;

#[psio::graphql_object(name = "Query")]
impl Errs {
    fn trio(&self) -> (Maybe, Maybe, Maybe) {
        (Ok(1), Err("no second".into()), Ok(3))
    }
    fn entry(&self) -> (u32, Result<String, String>) {
        (5, Err("no text".into()))
    }
    fn rows(&self) -> Vec<(String, Maybe)> {
        vec![("a".into(), Ok(1)), ("b".into(), Err("no b".into()))]
    }
    fn grid(&self) -> Vec<(Maybe, Maybe)> {
        vec![(Ok(1), Ok(2)), (Err("no cell".into()), Ok(4))]
    }
    fn soft(&self) -> Option<(u32, f64)> {
        Some((1, f64::NAN))
    }
    fn hard(&self) -> (u32, f64) {
        (1, f64::NAN)
    }
    fn softs(&self) -> Vec<Option<(String, f64)>> {
        vec![Some(("ok".into(), 1.5)), Some(("bad".into(), f64::INFINITY))]
    }
}

#[test]
fn errors_in_tuples() {
    use psio::graphql::exec::INDEX;
    let schema = schema_of::<Errs>().unwrap();
    assert_eq!(
        fields(&schema, "Query"),
        [
            "trio: [Int]!",
            "entry: Tuple_Int_OptionalString!",
            "rows: [Tuple_String_OptionalInt!]!",
            "grid: [[Int]!]!",
            "soft: Tuple_Int_Float",
            "hard: Tuple_Int_Float!",
            "softs: [Tuple_String_Float]!",
        ]
    );
    // The path of the one error of each query: an element of a tuple that
    // is a list is an index, a field of a tuple that is an object its unit.
    let expected: &[(&str, &[u32], &str)] = &[
        ("{ trio }", &[0, INDEX | 1], r#"{"trio":[1,null,3]}"#),
        ("{ grid }", &[0, INDEX | 1, INDEX], r#"{"grid":[[1,2],[null,4]]}"#),
        (
            "{ entry { _0 _1 __typename } }",
            &[0, 3],
            r#"{"entry":{"_0":5,"_1":null,"__typename":"Tuple_Int_OptionalString"}}"#,
        ),
        ("{ entry { _0 _1 } }", &[0, 3], r#"{"entry":{"_0":5,"_1":null}}"#),
        ("{ rows { _0 _1 } }", &[0, INDEX | 1, 3], r#"{"rows":[{"_0":"a","_1":1},{"_0":"b","_1":null}]}"#),
        ("{ soft { _0 _1 } entry { _0 } }", &[0, 3], r#"{"soft":null,"entry":{"_0":5}}"#),
        ("{ softs { _0 _1 } }", &[0, INDEX | 1, 3], r#"{"softs":[{"_0":"ok","_1":1.5},null]}"#),
        ("{ entry { _0 } hard { _0 _1 } }", &[3, 6], "null"),
    ];
    let recorded = std::fs::read_to_string(fixture("pql_cpp_tuple_errors.tsv")).expect("what the C++ test records");
    let recorded: Vec<Vec<&str>> = recorded.lines().map(|line| line.split('\t').collect()).collect();
    assert_eq!(recorded.len(), expected.len());
    for ((text, path, data), theirs) in expected.iter().zip(&recorded) {
        assert_eq!(theirs[0], *text);
        let query = Query::new(&schema, text, None, &Variables::new(), None).unwrap_or_else(|e| panic!("{text}: {e}"));
        // The query the C++ client compiled against the C++ schema, after
        // its signature (each library's fields have their own).
        assert_eq!(hex(&query.pql), theirs[1][16..], "{text}: the query");
        let mut wire = Vec::new();
        let errors = execute(&Errs, &query.pql, &mut wire).unwrap_or_else(|e| panic!("{text}: {}", e.0));
        assert_eq!(errors.len(), 1, "{text}");
        assert_eq!(errors[0].path, *path, "{text}");
        // The answer the C++ service gave: data and errors, byte for byte.
        let answer = respond(&Errs, &query.pql, &Limits::default());
        assert_eq!(hex(&answer), theirs[2], "{text}: the answer");
        let json = query.response_json(&schema, None, &answer).unwrap_or_else(|e| panic!("{text}: {e}"));
        assert!(json.starts_with(&format!(r#"{{"data":{data},"errors":[{{"message":"#)), "{text}: {json}");
    }
}
