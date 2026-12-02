//! `pql_query!`: a GraphQL query prepared when the client is compiled.
//!
//! ```ignore
//! psio_pql_macros::pql_query! {
//!     pub mod holdings,
//!     schema = "../tokens-query/schema.bin",        // from CARGO_MANIFEST_DIR
//!     scalars(AccountNumber = crate::AccountNumber),
//!     query = r#"
//!         query($user: AccountNumber!, $first: Int = 25, $after: String) {
//!           holdings(user: $user, first: $first, after: $after) {
//!             edges { node { token { id precision } balance } cursor }
//!             pageInfo { hasNextPage endCursor }
//!           }
//!         }"#,
//! }
//!
//! let body = holdings::Variables { user, first: None, after: None }.request()?;
//! match holdings::read(&post(&body))? {
//!     holdings::Answer::Data { data: Some(data), errors } => data.holdings.edges[0].node.balance ..,
//!     ..
//! }
//! ```
//!
//! The schema is the *bytes* a service publishes
//! (`psio::graphql::service::published_schema`), in a file its build or its
//! tests write: a macro cannot evaluate the service's types, and a file is
//! what a client in another repository or language has anyway. The macro
//! reads it, prepares the query (psio's parser and compiler, built for the
//! host) and expands to the module `psio::graphql::codegen` writes: the
//! query as a constant, a `Variables` struct that packs a request, and
//! structs mirroring the selection that decode the answer. The client's own
//! code uses `psio::graphql::prepared` and the PSSZ derives only: no parser.
//!
//! It fails loudly, twice over: when the text does not compile against the
//! schema file, the client does not build; and a client built against a
//! schema the service no longer has is answered `OtherDefinitions` (the
//! query's signature), not misread. Keeping the file itself honest is a
//! test in the service's crate that compares it with
//! `published_schema::<Query>()`.
//!
//! Arguments, separated by commas:
//!
//! * `[pub] mod name` — the module to write;
//! * `schema = "path"` — the schema bytes, relative to the manifest
//!   directory of the crate being compiled;
//! * `query = "text"` — one operation (or several and `operation = "Name"`);
//! * `scalars(Name = path::Type, ..)` — the Rust type of a GraphQL scalar
//!   that is not an integer, a float, a boolean or a string (see
//!   `psio::graphql::codegen`);
//! * `bound = "{..}"` — JSON: variables given their values now (those
//!   `@skip` / `@include` test; those inside a list or an input object);
//! * `psio = path` — the psio crate, when it is not `::psio`.

use proc_macro::TokenStream;
use syn::parse::{Parse, ParseStream};
use syn::{Ident, LitStr, Token, Visibility};

struct Input {
    visibility: Visibility,
    name: Ident,
    schema: Option<LitStr>,
    query: Option<LitStr>,
    operation: Option<LitStr>,
    bound: Option<LitStr>,
    psio: Option<syn::Path>,
    scalars: Vec<(Ident, syn::Type)>,
}

impl Parse for Input {
    fn parse(input: ParseStream) -> syn::Result<Self> {
        let visibility: Visibility = input.parse()?;
        input.parse::<Token![mod]>()?;
        let name: Ident = input.parse()?;
        let mut out = Input { visibility, name, schema: None, query: None, operation: None, bound: None, psio: None, scalars: Vec::new() };
        while input.peek(Token![,]) {
            input.parse::<Token![,]>()?;
            if input.is_empty() {
                break;
            }
            let key: Ident = input.parse()?;
            match key.to_string().as_str() {
                "scalars" => {
                    let content;
                    syn::parenthesized!(content in input);
                    while !content.is_empty() {
                        let scalar: Ident = content.parse()?;
                        content.parse::<Token![=]>()?;
                        let ty: syn::Type = content.parse()?;
                        out.scalars.push((scalar, ty));
                        if content.peek(Token![,]) {
                            content.parse::<Token![,]>()?;
                        }
                    }
                }
                "psio" => {
                    input.parse::<Token![=]>()?;
                    out.psio = Some(input.parse()?);
                }
                other => {
                    input.parse::<Token![=]>()?;
                    let value: LitStr = input.parse()?;
                    match other {
                        "schema" => out.schema = Some(value),
                        "query" => out.query = Some(value),
                        "operation" => out.operation = Some(value),
                        "bound" => out.bound = Some(value),
                        _ => return Err(syn::Error::new(key.span(), "pql_query!: expected schema, query, operation, bound, scalars or psio")),
                    }
                }
            }
        }
        Ok(out)
    }
}

fn tokens_text(tokens: impl quote::ToTokens) -> String {
    tokens.to_token_stream().to_string()
}

fn expand(input: Input) -> Result<proc_macro2::TokenStream, syn::Error> {
    let here = proc_macro2::Span::call_site();
    let schema_path = input.schema.ok_or_else(|| syn::Error::new(here, "pql_query!: `schema = \"path\"` is missing"))?;
    let query = input.query.ok_or_else(|| syn::Error::new(here, "pql_query!: `query = \"text\"` is missing"))?;
    let manifest = std::env::var("CARGO_MANIFEST_DIR").unwrap_or_default();
    let path = std::path::Path::new(&manifest).join(schema_path.value());
    let bytes = std::fs::read(&path)
        .map_err(|e| syn::Error::new(schema_path.span(), format!("pql_query!: the schema {} cannot be read: {e}", path.display())))?;
    let schema = psio::graphql::GqlSchema::from_bytes(&bytes).map_err(|e| {
        syn::Error::new(schema_path.span(), format!("pql_query!: {} is not a published schema: {e}", path.display()))
    })?;
    let bound = match &input.bound {
        Some(json) => psio::graphql::variables_from_json(&json.value())
            .map_err(|e| syn::Error::new(json.span(), format!("pql_query!: bound: {e}")))?,
        None => psio::graphql::Variables::new(),
    };
    let scalars: Vec<(String, String)> =
        input.scalars.iter().map(|(name, ty)| (name.to_string(), tokens_text(ty.clone()))).collect();
    let scalars: Vec<(&str, &str)> = scalars.iter().map(|(name, ty)| (name.as_str(), ty.as_str())).collect();
    let psio_path = input.psio.as_ref().map_or_else(|| String::from("::psio"), |path| tokens_text(path.clone()).replace(' ', ""));
    let visibility = tokens_text(input.visibility.clone());
    let name = input.name.to_string();
    let options =
        psio::graphql::codegen::Options { name: &name, visibility: &visibility, scalars: &scalars, psio: &psio_path };
    let operation = input.operation.as_ref().map(LitStr::value);
    let module = psio::graphql::codegen::rust_module(&schema, &query.value(), operation.as_deref(), &bound, &options)
        .map_err(|e| syn::Error::new(query.span(), format!("pql_query!: {e} (schema: {})", path.display())))?;
    let mut tokens: proc_macro2::TokenStream =
        module.parse().map_err(|e| syn::Error::new(here, format!("pql_query!: the generated module does not parse: {e}")))?;
    // The schema file is an input of this crate's build: when it changes,
    // the crate is compiled again (and fails if the query no longer fits).
    let tracked: proc_macro2::TokenStream = format!(
        "const _: &[u8] = ::core::include_bytes!({:?});",
        path.to_str().ok_or_else(|| syn::Error::new(schema_path.span(), "pql_query!: the schema path is not UTF-8"))?
    )
    .parse()
    .expect("a const item");
    tokens.extend(tracked);
    Ok(tokens)
}

/// See the crate's documentation.
#[proc_macro]
pub fn pql_query(input: TokenStream) -> TokenStream {
    let input = syn::parse_macro_input!(input as Input);
    match expand(input) {
        Ok(tokens) => tokens.into(),
        Err(error) => error.to_compile_error().into(),
    }
}
