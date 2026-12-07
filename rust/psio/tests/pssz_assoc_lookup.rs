//! Lookup by key on the views of pssz maps and sets (`lower_bound`, `find`,
//! `contains`, `at`): what the C++ `view<map>` has, with the same order, so a
//! frame written by either language is searched by the other.
//!
//! The frames of the small cases are asserted as hex: they are the vectors
//! the C++ test of the same lookups uses.

use psio::key::KeyPack;
use psio::pssz::{BoundedMap, BoundedSet, BoundedString, RawString};
use psio::{to_key, to_pssz, PsszView};
use std::collections::{BTreeMap, BTreeSet, HashMap};

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// The names of the string vectors, in the order of their `key` encoding:
/// byte order, a prefix before what it is a prefix of, an embedded NUL
/// before every other continuation.
const NAMES: [&str; 6] = ["", "a", "a\0", "aa", "b", "é"];

#[test]
fn a_string_keyed_map_is_searched_in_the_order_of_its_bytes() {
    // Built in another order: the encoder writes the canonical one.
    let map: BTreeMap<String, u32> =
        [("b", 4), ("é", 5), ("", 0), ("aa", 3), ("a\0", 2), ("a", 1)]
            .into_iter()
            .map(|(k, v)| (k.to_string(), v))
            .collect();
    let bytes = to_pssz(&map);
    println!("string map  {}", hex(&bytes));
    assert_eq!(hex(&bytes), "1800000024000000310000003f0000004d0000005a000000080000000800000000000000080000000800000001000000610800000008000000020000006100080000000800000003000000616108000000080000000400000062080000000800000005000000c3a9");
    let view = PsszView::<BTreeMap<String, u32>>::new(&bytes).unwrap();
    assert_eq!(view.len(), NAMES.len());
    for (i, name) in NAMES.iter().enumerate() {
        assert_eq!(view.get(i).key().view().unwrap(), *name, "entry {i}");
        assert_eq!(view.lower_bound(name), i, "{name:?}");
        assert_eq!(view.find(name), Some(i), "{name:?}");
        assert!(view.contains(name));
        assert_eq!(view.at(name).map(|v| v.get()), Some(i as u32), "{name:?}");
    }
    // Keys that are not there: where they would be.
    for (name, at) in [("\0", 1), ("0", 1), ("a\0\0", 3), ("a\u{1}", 3), ("ab", 4), ("az", 4), ("c", 5), ("z", 5), ("é ", 6), ("\u{ffff}", 6)] {
        assert_eq!(view.lower_bound(name), at, "{name:?}");
        assert_eq!(view.find(name), None, "{name:?}");
        assert!(!view.contains(name));
        assert!(view.at(name).is_none());
        // the order of the search is the order of the key encoding
        let before = NAMES.iter().filter(|n| to_key(**n) < to_key(name)).count();
        assert_eq!(before, at, "{name:?}");
    }
    // The fallible forms answer the same.
    assert_eq!(view.try_lower_bound("aa").unwrap(), 3);
    assert_eq!(view.try_find("aa").unwrap(), Some(3));
    assert_eq!(view.try_at("ab").unwrap().map(|v| v.get()), None);
    // The general lookup (key encodings compared) agrees with the one in place.
    for name in NAMES.iter().chain(&["0", "ab", "z"]) {
        let owned = name.to_string();
        assert_eq!(view.try_lower_bound_by_key(&owned).unwrap(), view.lower_bound(name));
        assert_eq!(view.find_by_key(&owned), view.find(name));
        assert_eq!(view.contains_key(&owned), view.contains(name));
        assert_eq!(view.at_key(&owned).map(|v| v.get()), view.at(name).map(|v| v.get()));
    }
}

#[test]
fn integer_keys_are_searched_in_numeric_order() {
    // Signed: the order is not that of the little-endian bytes on the wire.
    let signed: BTreeMap<i32, String> =
        [(-5, "m5"), (-1, "m1"), (0, "zero"), (3, "three"), (1000, "k")]
            .into_iter()
            .map(|(k, v)| (k, v.to_string()))
            .collect();
    let bytes = to_pssz(&signed);
    println!("i32 map     {}", hex(&bytes));
    assert_eq!(hex(&bytes), "140000002200000030000000400000005100000008000000fbffffff080000006d3508000000ffffffff080000006d310800000000000000080000007a65726f080000000300000008000000746872656508000000e8030000080000006b");
    let view = PsszView::<BTreeMap<i32, String>>::new(&bytes).unwrap();
    for (i, (k, v)) in signed.iter().enumerate() {
        assert_eq!(view.find(k), Some(i));
        assert_eq!(view.at(k).unwrap().view().unwrap(), v);
    }
    for (k, at) in [(i32::MIN, 0), (-6, 0), (-4, 1), (-2, 1), (1, 3), (2, 3), (4, 4), (999, 4), (1001, 5), (i32::MAX, 5)] {
        assert_eq!(view.lower_bound(&k), at, "{k}");
        assert_eq!(view.find(&k), None, "{k}");
        assert_eq!(view.try_lower_bound_by_key(&k).unwrap(), at, "{k}");
    }

    let unsigned: BTreeMap<u64, u8> = [(1, 1), (255, 2), (256, 3), (1 << 40, 4)].into_iter().collect();
    let bytes = to_pssz(&unsigned);
    println!("u64 map     {}", hex(&bytes));
    assert_eq!(hex(&bytes), "100000001a000000240000002e0000000901000000000000000109ff00000000000000020900010000000000000309000000000001000004");
    let view = PsszView::<BTreeMap<u64, u8>>::new(&bytes).unwrap();
    for (k, at, found) in [(0u64, 0, false), (1, 0, true), (2, 1, false), (255, 1, true), (256, 2, true), (257, 3, false), (1 << 40, 3, true), (u64::MAX, 4, false)] {
        assert_eq!(view.lower_bound(&k), at, "{k}");
        assert_eq!(view.contains(&k), found, "{k}");
        assert_eq!(view.at(&k).map(|v| v.get()), unsigned.get(&k).copied(), "{k}");
    }

    // Every width, both signs: found at its place.
    macro_rules! every {
        ($($ty:ty),*) => {$(
            let keys: BTreeSet<$ty> = [<$ty>::MIN, <$ty>::MIN + 1, 0 as $ty, 1, 7, <$ty>::MAX - 1, <$ty>::MAX].into_iter().collect();
            let bytes = to_pssz(&keys);
            let view = PsszView::<BTreeSet<$ty>>::new(&bytes).unwrap();
            for (i, k) in keys.iter().enumerate() {
                assert_eq!(view.find(k), Some(i), "{} {k}", stringify!($ty));
                assert_eq!(view.find_by_key(k), Some(i), "{} {k}", stringify!($ty));
            }
            assert_eq!(view.find(&3), None);
            assert_eq!(view.lower_bound(&3), keys.iter().filter(|k| **k < 3).count());
        )*};
    }
    every!(u8, u16, u32, u64, u128, i8, i16, i32, i64, i128);
}

#[test]
fn a_set_is_searched_like_the_keys_of_a_map() {
    let set: BTreeSet<String> = NAMES.iter().map(|s| s.to_string()).collect();
    let bytes = to_pssz(&set);
    println!("string set  {}", hex(&bytes));
    assert_eq!(hex(&bytes), "1800000018000000190000001b0000001d0000001e000000616100616162c3a9");
    let view = PsszView::<BTreeSet<String>>::new(&bytes).unwrap();
    for (i, name) in NAMES.iter().enumerate() {
        assert_eq!(view.find(name), Some(i));
        assert_eq!(view.get(i).view().unwrap(), *name);
    }
    assert_eq!(view.lower_bound("ab"), 4);
    assert!(!view.contains("ab"));
    assert_eq!(view.try_find("ab").unwrap(), None);

    let ids: BoundedSet<u16, 8> = BoundedSet([3u16, 9, 300].into_iter().collect());
    let bytes = to_pssz(&ids);
    println!("u16 set     {}", hex(&bytes));
    assert_eq!(hex(&bytes), "030009002c01");
    let view = PsszView::<BoundedSet<u16, 8>>::new(&bytes).unwrap();
    assert_eq!((view.find(&9), view.find(&10), view.lower_bound(&10), view.lower_bound(&301)), (Some(1), None, 2, 3));
}

#[test]
fn an_empty_map_and_a_map_of_one() {
    let bytes = to_pssz(&BTreeMap::<String, u32>::new());
    let view = PsszView::<BTreeMap<String, u32>>::new(&bytes).unwrap();
    assert_eq!((view.lower_bound("a"), view.find("a"), view.contains("")), (0, None, false));
    assert!(view.at("a").is_none());

    let one: BTreeMap<String, u32> = [("m".to_string(), 9)].into();
    let bytes = to_pssz(&one);
    let view = PsszView::<BTreeMap<String, u32>>::new(&bytes).unwrap();
    assert_eq!((view.lower_bound("a"), view.lower_bound("m"), view.lower_bound("z")), (0, 0, 1));
    assert_eq!(view.at("m").map(|v| v.get()), Some(9));
}

/// The folder of the IPFS service: up to 512 names, each mapped to an id and
/// a size, looked up by a name known at run time.
#[test]
fn a_folder_of_512_names() {
    type Folder = BoundedMap<BoundedString<255>, (RawString, u64), 512>;
    let mut entries = BTreeMap::new();
    for i in 0..512u64 {
        // names that do not sort as their numbers do
        let name = format!("{}-file-{}.txt", (i * 7919) % 1000, i);
        entries.insert(BoundedString::<255>(name), (RawString(vec![0x12, 0x20, i as u8]), i * 1000));
    }
    assert_eq!(entries.len(), 512);
    let folder: Folder = BoundedMap(entries.clone());
    let bytes = to_pssz(&folder);
    let view = PsszView::<Folder>::new(&bytes).unwrap();
    assert_eq!(view.len(), 512);
    for (i, (name, (id, size))) in entries.iter().enumerate() {
        assert_eq!(view.find(&name.0), Some(i), "{}", name.0);
        let value = view.at(&name.0).unwrap();
        assert_eq!(value.field::<0>().view().0, &id.0[..]);
        assert_eq!(value.field::<1>().get(), *size);
        // a name that is not there, right behind one that is
        let absent = format!("{}~", name.0);
        assert_eq!(view.find(&absent), None);
        assert_eq!(view.lower_bound(&absent), i + 1);
    }
    assert!(!view.contains("no such file"));
}

#[test]
fn a_hash_map_is_the_same_value_kind() {
    let map: HashMap<String, u32> = NAMES.iter().enumerate().map(|(i, n)| (n.to_string(), i as u32)).collect();
    let bytes = to_pssz(&map);
    let ordered: BTreeMap<String, u32> = map.clone().into_iter().collect();
    assert_eq!(bytes, to_pssz(&ordered));
    let view = PsszView::<HashMap<String, u32>>::new(&bytes).unwrap();
    for (i, name) in NAMES.iter().enumerate() {
        assert_eq!(view.at(name).map(|v| v.get()), Some(i as u32));
    }
}

/// A key type with no comparison in place (a tuple, a float through `ByKey`):
/// the key encodings are compared.
#[test]
fn any_key_type_is_searched_by_its_key_encoding() {
    let map: BTreeMap<(u32, String), u8> =
        [((1, "b"), 1), ((1, "a"), 0), ((2, ""), 2), ((300, "x"), 3)]
            .into_iter()
            .map(|((n, s), v)| ((n, s.to_string()), v))
            .collect();
    let bytes = to_pssz(&map);
    println!("tuple map   {}", hex(&bytes));
    assert_eq!(hex(&bytes), "10000000260000003c000000510000000500000005000000000800000001000000080000006105000000050000000108000000010000000800000062050000000500000002080000000200000008000000050000000500000003080000002c0100000800000078");
    let view = PsszView::<BTreeMap<(u32, String), u8>>::new(&bytes).unwrap();
    for (i, (k, v)) in map.iter().enumerate() {
        assert_eq!(view.find_by_key(k), Some(i));
        assert_eq!(view.at_key(k).map(|x| x.get()), Some(*v));
    }
    for (k, at) in [((0, "z"), 0), ((1, "aa"), 1), ((1, "c"), 2), ((2, "a"), 3), ((301, ""), 4)] {
        let k = (k.0, k.1.to_string());
        assert_eq!(view.try_lower_bound_by_key(&k).unwrap(), at, "{k:?}");
        assert!(!view.contains_key(&k));
        let mut want = Vec::new();
        k.key_pack(&mut want);
        assert_eq!(map.keys().filter(|have| to_key(*have) < want).count(), at);
    }

    let floats: BTreeSet<psio::key::ByKey<f64>> =
        [-1.5, -0.0, 2.0, f64::INFINITY].into_iter().map(psio::key::ByKey).collect();
    let bytes = to_pssz(&floats);
    let view = PsszView::<BTreeSet<psio::key::ByKey<f64>>>::new(&bytes).unwrap();
    assert_eq!(view.find_by_key(&psio::key::ByKey(2.0)), Some(2));
    assert_eq!(view.find_by_key(&psio::key::ByKey(0.0)), Some(1)); // -0 is +0 as a key
    assert_eq!(view.try_lower_bound_by_key(&psio::key::ByKey(1.0)).unwrap(), 2);
    assert!(!view.contains_key(&psio::key::ByKey(1.0)));
}

/// Against the container itself, for many sets of keys: the search answers
/// what the map's own range does.
#[test]
fn the_search_agrees_with_the_container() {
    let mut state = 0x9E37_79B9_7F4A_7C15u64;
    let mut next = move || {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        state
    };
    for round in 0..200 {
        let n = (next() % 40) as usize;
        let mut map = BTreeMap::new();
        for _ in 0..n {
            let len = (next() % 4) as usize;
            let key: String = (0..len).map(|_| ['a', 'b', '\0', 'é', 'z'][(next() % 5) as usize]).collect();
            map.insert(key, next() as u32);
        }
        let bytes = to_pssz(&map);
        let view = PsszView::<BTreeMap<String, u32>>::new(&bytes).unwrap();
        for _ in 0..30 {
            let len = (next() % 4) as usize;
            let probe: String = (0..len).map(|_| ['a', 'b', '\0', 'é', 'z'][(next() % 5) as usize]).collect();
            let before = map.keys().filter(|k| k.as_str() < probe.as_str()).count();
            assert_eq!(view.lower_bound(&probe), before, "round {round} {probe:?}");
            assert_eq!(view.at(&probe).map(|v| v.get()), map.get(&probe).copied(), "round {round} {probe:?}");
            assert_eq!(view.try_lower_bound_by_key(&probe).unwrap(), before);
        }
    }
}

/// A frame that was not validated and is not in order: the search ends,
/// stays inside the bytes and does not panic; what it answers is not
/// promised. (The validator is what refuses such a frame.)
#[test]
fn a_frame_that_is_not_in_order_is_searched_without_harm() {
    let list: Vec<(String, u32)> = [("z", 0), ("a", 1), ("m", 2), ("a", 3), ("b", 4)]
        .into_iter()
        .map(|(k, v)| (k.to_string(), v))
        .collect();
    let bytes = to_pssz(&list); // a map has the wire shape of this list
    assert!(PsszView::<BTreeMap<String, u32>>::new(&bytes).is_err(), "the validator refuses it");
    let view = PsszView::<BTreeMap<String, u32>>::trusted(&bytes);
    for name in ["", "a", "b", "m", "n", "z", "zz"] {
        let at = view.try_lower_bound(name).unwrap();
        assert!(at <= 5);
        let _ = view.try_find(name).unwrap();
        let _ = view.try_at(name).unwrap();
    }
    // Cut short: an error, not a panic.
    for cut in 0..bytes.len() {
        let view = PsszView::<BTreeMap<String, u32>>::trusted(&bytes[..cut]);
        let _ = view.try_find("m");
        let _ = view.try_lower_bound_by_key(&"m".to_string());
    }
}
