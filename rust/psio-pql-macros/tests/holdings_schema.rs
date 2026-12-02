//! The schema file the client's queries are compiled against
//! (`tests/holdings-schema.bin`) is the schema the service publishes.
//!
//! This is the test a service's crate has so that the file cannot go stale
//! unnoticed: change a field of the service and this fails until the file
//! is written again (`PSIO_WRITE_FIXTURES=1`), and then every client query
//! that no longer fits fails to compile.

mod holdings_service;

#[test]
fn the_schema_file_is_the_schema_the_service_publishes() {
    let (bytes, _hash) = psio::graphql::service::published_schema::<holdings_service::Query>().unwrap();
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(holdings_service::SCHEMA_FILE, &bytes).unwrap();
    }
    assert_eq!(
        std::fs::read(holdings_service::SCHEMA_FILE).expect("tests/holdings-schema.bin (PSIO_WRITE_FIXTURES=1 writes it)"),
        bytes,
        "the service's schema changed: write the file again and rebuild the clients"
    );
}
