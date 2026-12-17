//! The schema the typed-read corpus is prepared against
//! (`conformance/pql/typed-schema.bin`, and its SDL with the service's
//! descriptions, `typed-schema.graphql`) is the schema the corpus's service
//! publishes. `PSIO_WRITE_FIXTURES=1` writes the two files; the queries of
//! `tests/typed_read.rs` are then compiled against them.
//!
//! The fault this catches: a field of the service changed and the file a
//! client in another language prepares against was left as it was.

mod typed_service;

#[test]
fn the_schema_files_are_the_schema_the_service_publishes() {
    let schema = psio::graphql::schema_of::<typed_service::Query>().unwrap();
    let (bytes, _hash) = psio::graphql::service::published_schema::<typed_service::Query>().unwrap();
    let sdl = psio::graphql::to_sdl(&schema);
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(typed_service::SCHEMA_FILE, &bytes).unwrap();
        std::fs::write(typed_service::SDL_FILE, &sdl).unwrap();
    }
    assert_eq!(
        std::fs::read(typed_service::SCHEMA_FILE).expect("conformance/pql/typed-schema.bin (PSIO_WRITE_FIXTURES=1 writes it)"),
        bytes,
        "the service's schema changed: write the file again and rebuild the clients"
    );
    assert_eq!(std::fs::read_to_string(typed_service::SDL_FILE).unwrap(), sdl);
    // What the service says about itself is in the text, and not in the bytes.
    assert!(sdl.contains("The row's key, and its cursor: beyond 2^53."));
    let loaded = psio::graphql::GqlSchema::from_bytes(&bytes).unwrap();
    assert!(!psio::graphql::to_sdl(&loaded).contains("beyond 2^53"));
}
