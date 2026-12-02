//! The pql client given well-formed hostile schemas together with hostile
//! answers (gofractally/psio#24).
//!
//! The schemas are the ones the C++ test writes
//! (`cpp/tests/graphql_pql_hostile_schema_tests.cpp`, built with exceptions,
//! run with `PSIO_PQL_HOSTILE_DUMP=<dir>`): a real schema decoded, changed
//! into what no generated schema says, and encoded again. Here every one is
//! read with `PSIO_PQL_HOSTILE_DIR=<dir>` and every client entry point is
//! run on it. Required: an answer or an error, never a panic, in bounded
//! time. Without the variable the test does nothing.

use psio::graphql::{introspect, to_graphql, to_sdl, GqlSchema, Query, Variables};
use serde_json::Value;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::time::{Duration, Instant};

const INTROSPECTION: &str = "{ __schema { queryType { name } mutationType { name } types { kind name fields { name args \
    { name type { kind name ofType { kind name ofType { kind name } } } } type { kind name ofType { kind name ofType \
    { kind name ofType { kind name } } } } } possibleTypes { name } } } }";

struct Run {
    problems: Vec<String>,
    slowest: Duration,
    calls: usize,
}

impl Run {
    fn call<T>(&mut self, what: &str, file: &str, f: impl FnOnce() -> T) -> Option<T> {
        let start = Instant::now();
        let out = catch_unwind(AssertUnwindSafe(f));
        let took = start.elapsed();
        self.calls += 1;
        self.slowest = self.slowest.max(took);
        if took > Duration::from_secs(2) {
            self.problems.push(format!("{file}: {what} took {took:?}"));
        }
        match out {
            Ok(value) => Some(value),
            Err(panic) => {
                let text = panic
                    .downcast_ref::<String>()
                    .cloned()
                    .or_else(|| panic.downcast_ref::<&str>().map(|s| s.to_string()))
                    .unwrap_or_default();
                self.problems.push(format!("{file}: {what} panicked: {text}"));
                None
            }
        }
    }
}

fn hex(text: &str) -> Vec<u8> {
    (0..text.len() / 2).map(|i| u8::from_str_radix(&text[2 * i..2 * i + 2], 16).unwrap()).collect()
}

#[test]
fn a_hostile_schema_with_hostile_answers_is_an_answer_or_an_error() {
    let Ok(dir) = std::env::var("PSIO_PQL_HOSTILE_DIR") else {
        eprintln!("PSIO_PQL_HOSTILE_DIR is not set: nothing run");
        return;
    };
    let cases: Value = serde_json::from_str(include_str!("../../../conformance/pql/cases.json")).unwrap();
    let cases: Vec<(String, Vec<u8>)> = cases
        .as_array()
        .unwrap()
        .iter()
        .filter(|c| matches!(c["variables"].as_str().unwrap_or("").trim(), "" | "{}" | "null"))
        .map(|c| (c["text"].as_str().unwrap().to_string(), hex(c["answer"].as_str().unwrap_or(""))))
        .collect();
    assert!(!cases.is_empty());

    let mut files: Vec<_> = std::fs::read_dir(&dir)
        .unwrap()
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| p.extension().is_some_and(|x| x == "bin"))
        .collect();
    files.sort();
    assert!(!files.is_empty(), "no schemas in {dir}");

    // A panic is caught and reported at the end; keep the default hook quiet.
    std::panic::set_hook(Box::new(|_| {}));
    let mut run = Run { problems: Vec::new(), slowest: Duration::ZERO, calls: 0 };
    let (mut read, mut refused, mut compiled, mut answers) = (0usize, 0usize, 0usize, 0usize);
    let mut seed = 0x9E37_79B9_7F4A_7C15u64;
    let mut next = move || {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed
    };
    for path in &files {
        let file = path.file_name().unwrap().to_string_lossy().to_string();
        let bytes = std::fs::read(path).unwrap();
        let Some(schema) = run.call("from_bytes", &file, || GqlSchema::from_bytes(&bytes)) else { continue };
        let Ok(schema) = schema else {
            refused += 1;
            continue;
        };
        read += 1;
        run.call("to_sdl", &file, || to_sdl(&schema));
        run.call("introspect", &file, || introspect(&schema, INTROSPECTION, &Variables::new()));
        for (text, answer) in &cases {
            let Some(Ok(query)) = run.call("compile", &file, || Query::new(&schema, text, None, &Variables::new(), None))
            else {
                continue;
            };
            compiled += 1;
            run.call("to_graphql", &file, || to_graphql(&schema, &query, None).ok());
            let mut offer = |run: &mut Run, bytes: &[u8]| {
                answers += 1;
                let plain = bytes.len() % 2 == 0;
                run.call("response_json", &file, || query.response_json_as(&schema, None, bytes, plain).ok());
            };
            offer(&mut run, answer);
            if answer.is_empty() {
                continue;
            }
            for _ in 0..6 {
                offer(&mut run, &answer[..next() as usize % answer.len()]);
            }
            for _ in 0..10 {
                let mut damaged = answer.clone();
                for _ in 0..1 + next() % 4 {
                    let at = next() as usize % damaged.len();
                    damaged[at] = match next() % 4 {
                        0 => next() as u8,
                        1 => damaged[at] ^ (1 << (next() % 8)),
                        2 => 0xFF,
                        _ => 0,
                    };
                }
                offer(&mut run, &damaged);
            }
            for fill in [0x00u8, 0xFF, 0x7F, 0x01, 0x80] {
                let length = [1usize, 4, 8, 16, 64, 300, 4096][next() as usize % 7];
                let mut made = vec![0u8];
                made.extend_from_slice(&(length as u32).to_le_bytes());
                made.extend(std::iter::repeat(fill).take(length));
                made.extend_from_slice(&[0, 0, 0, 0]);
                offer(&mut run, &made);
            }
        }
    }
    let _ = std::panic::take_hook();
    eprintln!(
        "hostile schemas: {} read, {refused} refused by from_bytes; queries compiled: {compiled}; answers offered: \
         {answers}; calls: {}; slowest: {:?}",
        read, run.calls, run.slowest
    );
    let mut kinds: Vec<String> = run
        .problems
        .iter()
        .map(|p| p.splitn(2, ": ").nth(1).unwrap_or(p).chars().take(160).collect())
        .collect();
    kinds.sort();
    kinds.dedup();
    assert!(
        run.problems.is_empty(),
        "{} problems, {} distinct:\n{}\nfirst: {}",
        run.problems.len(),
        kinds.len(),
        kinds.join("\n"),
        run.problems[0]
    );
    assert!(read + refused == files.len());
}

/// The limit on zero-size elements is the reader's, not the format's: off,
/// the same bytes are read; on, they are refused, and the refusal says so.
#[test]
fn the_zero_size_element_limit_is_the_readers_to_set() {
    use psio::pssz::dynamic::{self, json, Options, ReadLimits};
    use psio::pssz::schema_ir::{AnyType, AnyValue, Array, Schema, Struct};
    use psio::{Json, Pssz};
    let schema = Schema::default();
    let empty = AnyType::new(AnyValue::Struct(Struct { members: vec![], attributes: vec![] }));
    let inner = AnyType::new(AnyValue::Array(Array { r#type: Box::new(empty), len: 1000 }));
    let ty = AnyType::new(AnyValue::Array(Array { r#type: Box::new(inner), len: 3000 })); // 3,000,000 elements

    // The defaults refuse it, as a refusal and not as malformed bytes.
    let refused = dynamic::decode_compatible::<Pssz>(&schema, &ty, &[]).unwrap_err();
    assert!(dynamic::refused_by_read_limits(&refused), "{refused:?}");

    // A reader that says so reads it.
    let none = ReadLimits::none();
    let read = dynamic::decode_compatible_with::<Pssz>(&schema, &ty, &[], Options::default().limits(&none));
    assert!(read.is_ok());
    assert_eq!(none.zero_size_elements(), None);

    // One budget across calls: 3,003,000 are asked for (the 3,000 outer
    // elements take no bytes either), twice.
    let budget = ReadLimits::new(5_000_000);
    assert!(json::pssz_to_json_within::<Json>(&schema, &ty, &[], None, &budget).is_ok());
    assert_eq!(budget.zero_size_elements(), Some(5_000_000 - 3_003_000));
    assert!(json::pssz_to_json_within::<Json>(&schema, &ty, &[], None, &budget).is_err());

    // Bytes that are wrong are not a refusal under the limits.
    let wrong = dynamic::decode_compatible::<Pssz>(&schema, &ty, &[0]).unwrap_err();
    assert!(!dynamic::refused_by_read_limits(&wrong), "{wrong:?}");
}
