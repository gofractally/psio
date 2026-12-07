//! Writes the schema the service publishes to `schema.bin`, which the
//! bench's `pql_query!` clients are compiled against. The bench checks that
//! the file is current.
//!
//!     cargo run --release --features pql --bin write_schema

fn main() {
    let (bytes, hash) = psio::graphql::service::published_schema::<pql_vs_graphql_bench::PqlQuery>().expect("a schema");
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/schema.bin");
    std::fs::write(path, &bytes).expect("schema.bin");
    println!("{path}: {} bytes, hash {hash:08x}", bytes.len());
}
