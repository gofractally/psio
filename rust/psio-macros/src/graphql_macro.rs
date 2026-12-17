//! `#[derive(GraphqlObject)]` and `#[psio::graphql_object]`: the slot
//! handlers of `psio::graphql`.
//!
//! * `#[derive(GraphqlObject)]` on a struct with named fields: each field is
//!   a GraphQL field, in declaration order, named in camelCase.
//!   `#[graphql(skip)]` hides a field (its slot stays, with no handler);
//!   `#[graphql(flatten)]` puts the fields of a field's object type in its
//!   place;
//!   `#[graphql(name = "x")]` renames a field or the type;
//!   `#[graphql(id)]` makes a field (an integer or a string, or an `Option`
//!   of one) the scalar `ID`: a string in the response, an integer as its
//!   digits (also on a method of an `impl` block);
//!   `#[graphql(view)]` on the struct makes it a field's value through a
//!   view of its stored row as well (`PsszView<T>`: the type also derives
//!   `PsszView`): selected fields are copied from the row without decoding
//!   it, and a selection of the whole record copies the row;
//!   `#[graphql(complex)]` on the struct adds the methods of its
//!   `#[psio::graphql_object(complex)]` impl block after the fields.
//! * `#[psio::graphql_object]` on an inherent `impl` block: each `&self`
//!   method is a field whose arguments are the method's parameters. Without
//!   `complex` the block is the whole object type (a query root); with it,
//!   the block supplies the methods of a type that derives `GraphqlObject`.
//!   `#[graphql(skip)]` leaves a method out; `#[graphql(name = "x")]`
//!   renames a method. An `async fn` is polled once: it must not wait.
//! * `#[pql(skip)]` is `skip` for this layer only, where a type or a block
//!   also carries another GraphQL derive.
//!
//! * `#[derive(GraphqlUnion)]` on an enum whose variants each hold one object
//!   type: a GraphQL union of those types.
//! * A generic type is named after its type parameters:
//!   `Connection<Balance>` is `BalanceConnection`.
//!
//! # Descriptions
//!
//! The doc comment of a derived type, of a field, of a method and of the
//! `impl` block that is a whole object type is its GraphQL description: the
//! `///` lines joined, their common leading space removed, Markdown kept as
//! written. `#[graphql(desc = "..")]` gives one in the comment's place.
//!
//! Rust takes no doc comment on a parameter, so an argument is described in
//! one of two ways:
//!
//! * an attribute on the parameter, `#[graphql(desc = "..")]`;
//! * a bullet in the method's comment, a line of the form
//!   ``- `name`: text`` (the parameter's Rust name or its GraphQL name),
//!   continued by the indented lines that follow it. The bullet is the
//!   argument's description and is taken out of the method's; a bullet that
//!   names no parameter stays where it is. A heading `# Arguments` (or
//!   `Arguments:`) that is left with nothing under it goes too.
//!
//! ```ignore
//! /// The transfers of an account, newest first.
//! ///
//! /// - `first`: how many, 100 at most.
//! /// - `after`: the cursor of the last transfer already seen
//! ///   (`pageInfo.endCursor`).
//! fn transfers(&self, #[graphql(desc = "Whose.")] account: u64, first: Option<u32>, after: Option<u64>) -> ..
//! ```
//!
//! The attribute wins where an argument has both.
//!
//! `#[graphql(deprecated = "why")]` (or `deprecated` alone; `deprecation`
//! is read as well, as async-graphql spells it) on a field or a method marks
//! it `@deprecated`.
//!
//! None of this is in a field's signature or in the schema's published
//! bytes: a description is in the SDL text and in introspection only.
//!
//! # A parameter that must not show
//!
//! Two options exist for `psio::graphql::connection`, whose types gained a
//! cursor parameter and must be, with a `String` cursor, what they were
//! without it:
//!
//! * `#[graphql(cursor = "C")]` on a type: `C` is not one of the parameters
//!   the type is named after and keyed by. While it is `String` (or `str`)
//!   the name and the key are those of the type without the parameter;
//!   any other cursor adds `By<its scalar name>` to the name and its key
//!   to the key.
//! * `#[graphql(signature_as = "..")]` on a field: the type text the
//!   field's signature is made of, in place of the text of its type as
//!   written (`cursor: C` is signed as `String` was). The wire facts of the
//!   real type are folded in as for any field, so two cursor types still
//!   give two signatures.
//!
//! Options this file does not know are ignored, so a type can derive
//! async-graphql's `SimpleObject` beside `GraphqlObject` while a service
//! moves from one to the other; the two agree on `skip`, `flatten`,
//! `complex` and `name`.
//!
//! `#[graphql(crate = "path")]` names the psio crate when it is not `::psio`.

use proc_macro2::TokenStream;
use quote::{format_ident, quote};
use syn::{spanned::Spanned, Data, DeriveInput, Fields, FnArg, ImplItem, ItemImpl, Lit, Meta, NestedMeta, Pat};

#[derive(Default)]
struct Opts {
    skip: bool,
    complex: bool,
    flatten: bool,
    view: bool,
    id: bool,
    cost: Option<u32>,
    name: Option<String>,
    krate: Option<syn::Path>,
    /// `desc = ".."`: the description, in place of the doc comment.
    desc: Option<String>,
    /// `deprecated` / `deprecated = ".."`: the reason.
    deprecated: Option<String>,
    /// `signature_as = ".."` on a field: the type text its signature is
    /// made of, in place of the text of its type. For a field whose type
    /// gained a parameter and whose signature must stay what it was.
    signature_as: Option<String>,
    /// `cursor = "C"` on a type: the type parameter that is a connection's
    /// cursor. While it is `String` the type's name and key are those of
    /// the type without the parameter; otherwise the name ends in
    /// `By<the cursor's scalar>`.
    cursor: Option<syn::Ident>,
}

/// What a field is `@deprecated` with when no reason is given (the
/// specification's default).
const NO_REASON: &str = "No longer supported";

fn read_nested(nested: impl IntoIterator<Item = NestedMeta>, opts: &mut Opts) -> syn::Result<()> {
    for item in nested {
        match &item {
            // `skip_output` is async-graphql's "not a field, still an input
            // member": this layer only has the output side.
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("skip") || p.is_ident("skip_output") => opts.skip = true,
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("complex") => opts.complex = true,
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("flatten") => opts.flatten = true,
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("view") => opts.view = true,
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("id") => opts.id = true,
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("name") => match &nv.lit {
                Lit::Str(s) => opts.name = Some(s.value()),
                other => return Err(syn::Error::new(other.span(), "expected a string")),
            },
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("desc") => match &nv.lit {
                Lit::Str(s) => opts.desc = Some(s.value()),
                other => return Err(syn::Error::new(other.span(), "expected a string")),
            },
            NestedMeta::Meta(Meta::Path(p)) if p.is_ident("deprecated") => opts.deprecated = Some(NO_REASON.into()),
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("deprecated") || nv.path.is_ident("deprecation") => {
                match &nv.lit {
                    Lit::Str(s) => opts.deprecated = Some(s.value()),
                    // async-graphql's `deprecation = true`.
                    Lit::Bool(b) if b.value => opts.deprecated = Some(NO_REASON.into()),
                    Lit::Bool(_) => (),
                    other => return Err(syn::Error::new(other.span(), "expected a string")),
                }
            }
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("signature_as") => match &nv.lit {
                Lit::Str(s) => opts.signature_as = Some(s.value().split_whitespace().collect()),
                other => return Err(syn::Error::new(other.span(), "expected a string")),
            },
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("cursor") => match &nv.lit {
                Lit::Str(s) => opts.cursor = Some(s.parse()?),
                other => return Err(syn::Error::new(other.span(), "expected a string")),
            },
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("cost") => match &nv.lit {
                Lit::Int(n) => opts.cost = Some(n.base10_parse()?),
                other => return Err(syn::Error::new(other.span(), "expected an integer")),
            },
            NestedMeta::Meta(Meta::NameValue(nv)) if nv.path.is_ident("crate") => match &nv.lit {
                Lit::Str(s) => opts.krate = Some(s.parse()?),
                other => return Err(syn::Error::new(other.span(), "expected a string")),
            },
            // Another derive may read `#[graphql(..)]` too (async-graphql
            // does, with these same words for skip / flatten / complex /
            // name): what is not ours is left to it.
            _ => (),
        }
    }
    Ok(())
}

fn read_attrs(attrs: &[syn::Attribute]) -> syn::Result<Opts> {
    let mut opts = Opts::default();
    // `#[pql(..)]` is read here only: `#[pql(skip)]` leaves a field or a
    // method out of this layer and in another derive's.
    for attr in attrs.iter().filter(|a| a.path.is_ident("graphql") || a.path.is_ident("pql")) {
        match attr.parse_meta()? {
            Meta::List(list) => read_nested(list.nested, &mut opts)?,
            other => return Err(syn::Error::new(other.span(), "expected #[graphql(...)]")),
        }
    }
    Ok(opts)
}

/// The lines of a doc comment as one text: blank lines at either end
/// dropped, the leading space every other line shares removed, and trailing
/// space with it. `None` when nothing is left.
fn trim_doc(lines: &[&str]) -> Option<String> {
    let indent = |line: &str| line.len() - line.trim_start_matches(' ').len();
    let common = lines.iter().filter(|line| !line.trim().is_empty()).map(|line| indent(line)).min()?;
    let mut text: Vec<&str> =
        lines.iter().map(|line| if line.trim().is_empty() { "" } else { line[common..].trim_end() }).collect();
    while text.last() == Some(&"") {
        text.pop();
    }
    let first = text.iter().position(|line| !line.is_empty())?;
    Some(text[first..].join("\n"))
}

/// The doc comment on an item (`#[doc = ".."]` per `///` line), as a
/// description.
fn doc_of(attrs: &[syn::Attribute]) -> Option<String> {
    let mut text = Vec::new();
    for attr in attrs.iter().filter(|a| a.path.is_ident("doc")) {
        // `#[doc(hidden)]` and the like are not text.
        if let Ok(Meta::NameValue(syn::MetaNameValue { lit: Lit::Str(line), .. })) = attr.parse_meta() {
            text.push(line.value());
        }
    }
    // A `/** .. */` comment is one attribute of several lines, each of
    // which may start with the ` * ` such comments are drawn with: when
    // every line after the first does, that is not text.
    let mut lines: Vec<&str> = Vec::new();
    for part in &text {
        let mut rows = part.split('\n');
        lines.extend(rows.next());
        let rest: Vec<&str> = rows.collect();
        let starred = |row: &&str| row.trim().is_empty() || row.trim_start().starts_with('*');
        if rest.iter().any(|row| !row.trim().is_empty()) && rest.iter().all(starred) {
            lines.extend(rest.iter().map(|row| row.trim_start().strip_prefix('*').unwrap_or("")));
        } else {
            lines.extend(rest);
        }
    }
    trim_doc(&lines)
}

/// The description of an item: `desc = ".."`, else its doc comment.
fn description_of(opts: &Opts, attrs: &[syn::Attribute]) -> Option<String> {
    opts.desc.clone().or_else(|| doc_of(attrs))
}

/// `Option<String>` as the tokens of that value.
fn option_tokens(text: &Option<String>) -> TokenStream {
    match text {
        Some(text) => quote!(::core::option::Option::Some(::std::string::String::from(#text))),
        None => quote!(::core::option::Option::None),
    }
}

/// ``- `name`: text`` (or with `*`): the name and the text.
fn bullet_of(line: &str) -> Option<(&str, &str)> {
    let rest = line.strip_prefix("- ").or_else(|| line.strip_prefix("* "))?;
    let (name, rest) = rest.trim_start().strip_prefix('`')?.split_once('`')?;
    Some((name, rest.strip_prefix(':')?.trim()))
}

fn is_arguments_heading(line: &str) -> bool {
    let line = line.trim().trim_start_matches('#').trim().trim_end_matches(':');
    line.eq_ignore_ascii_case("arguments")
}

/// Takes the argument bullets out of a method's description (the
/// convention in this file's documentation). `names` are the parameters,
/// each by its Rust name and its GraphQL name. Returns what is left of the
/// description and, per parameter, the text of its bullet.
fn lift_args(doc: &str, names: &[(String, String)]) -> (Option<String>, Vec<Option<String>>) {
    let mut found: Vec<Option<String>> = vec![None; names.len()];
    let lines: Vec<&str> = doc.split('\n').collect();
    let mut kept: Vec<&str> = Vec::new();
    let mut fenced = false;
    let mut at = 0;
    while at < lines.len() {
        let line = lines[at];
        if line.trim_start().starts_with("```") {
            fenced = !fenced;
        }
        let index = (!fenced)
            .then(|| bullet_of(line))
            .flatten()
            .and_then(|(name, _)| names.iter().position(|(rust, graphql)| rust == name || graphql == name))
            .filter(|index| found[*index].is_none());
        let Some(index) = index else {
            kept.push(line);
            at += 1;
            continue;
        };
        let first = bullet_of(line).map_or("", |(_, text)| text);
        at += 1;
        let begin = at;
        while at < lines.len() && lines[at].starts_with([' ', '\t']) && !lines[at].trim().is_empty() {
            at += 1;
        }
        let more = trim_doc(&lines[begin..at]);
        found[index] = Some(match (first.is_empty(), more) {
            (false, Some(more)) => format!("{first}\n{more}"),
            (false, None) => first.to_string(),
            (true, more) => more.unwrap_or_default(),
        });
    }
    if found.iter().any(Option::is_some) {
        // A heading the bullets were under, with none left under it.
        let mut index = 0;
        while index < kept.len() {
            let next = kept[index + 1..].iter().find(|line| !line.trim().is_empty());
            if is_arguments_heading(kept[index]) && !next.is_some_and(|line| line.starts_with("- ") || line.starts_with("* ")) {
                kept.remove(index);
            } else {
                index += 1;
            }
        }
        // One blank line where the bullets stood between two paragraphs.
        kept.dedup_by(|next, line| next.is_empty() && line.is_empty());
    }
    (trim_doc(&kept), found)
}

fn camel(name: &str) -> String {
    let name = name.trim_start_matches("r#");
    let mut out = String::new();
    let mut upper = false;
    for (i, c) in name.chars().enumerate() {
        if c == '_' && i > 0 && !out.is_empty() {
            upper = true;
        } else if upper {
            out.extend(c.to_uppercase());
            upper = false;
        } else {
            out.push(c);
        }
    }
    out
}

/// FNV-1a of what defines a field in the source: its name and the text of
/// its type and arguments. The generated code mixes in the wire facts of the
/// types, which only the compiler knows.
fn text_signature(parts: &[String]) -> u64 {
    let mut hash = 0xcbf2_9ce4_8422_2325u64;
    for part in parts {
        for byte in part.bytes().chain(std::iter::once(0)) {
            hash = (hash ^ u64::from(byte)).wrapping_mul(0x0000_0100_0000_01b3);
        }
    }
    hash
}

fn type_text(ty: &syn::Type) -> String {
    quote!(#ty).to_string().split_whitespace().collect()
}

fn krate(opts: &Opts) -> TokenStream {
    match &opts.krate {
        Some(path) => quote!(#path),
        None => quote!(::psio),
    }
}

/// `generics` with `Output` required of every type parameter.
fn bounded(generics: &syn::Generics, g: &TokenStream) -> syn::Generics {
    let mut generics = generics.clone();
    for param in generics.type_params_mut() {
        param.bounds.push(syn::parse_quote!(#g::Output));
    }
    generics
}

/// The GraphQL name of a type: the `name` option, else the identifier, after
/// the names of its type parameters (`Connection<Balance>`: `BalanceConnection`).
///
/// A cursor parameter (`cursor = "C"`) is not among them: it adds
/// `By<its scalar>` after the identifier unless it is `String`
/// (`Connection<Transfer, u64>`: `TransferConnectionByUInt64`).
fn name_expr(opts: &Opts, ident: &str, generics: &syn::Generics, g: &TokenStream) -> TokenStream {
    let cursor = opts.cursor.as_ref();
    let params: Vec<_> = generics.type_params().map(|p| &p.ident).filter(|p| Some(*p) != cursor).collect();
    let suffix = cursor.map(|c| quote!(name.push_str(&#g::connection::cursor_suffix::<#c>());));
    match (&opts.name, params.is_empty() && cursor.is_none()) {
        (Some(name), _) => quote!(::std::borrow::Cow::Borrowed(#name)),
        (None, true) => quote!(::std::borrow::Cow::Borrowed(#ident)),
        (None, false) => quote! {{
            let mut name = ::std::string::String::new();
            #(name.push_str(&<#params as #g::Output>::type_name());)*
            name.push_str(#ident);
            #suffix
            ::std::borrow::Cow::Owned(name)
        }},
    }
}

enum Kind {
    Object,
    Union,
}

/// `Output::KEY` of a type declared here: its path, then the keys of its
/// type parameters. (Not known for a type with a const parameter.)
///
/// A cursor parameter (`cursor = "C"`) that is `String` adds nothing: the
/// key is the one the type had without the parameter.
fn key_expr(g: &TokenStream, generics: &syn::Generics, path: &str, cursor: Option<&syn::Ident>) -> TokenStream {
    if generics.const_params().next().is_some() {
        return quote!(0u64);
    }
    let key = |params: &[&syn::Ident]| {
        quote! {
            #g::exec::join_keys(&[
                #g::exec::type_key(::core::concat!(::core::module_path!(), "::", #path))
                #(, <#params as #g::Output>::KEY)*
            ])
        }
    };
    let all: Vec<&syn::Ident> = generics.type_params().map(|p| &p.ident).collect();
    match cursor {
        None => key(&all),
        Some(cursor) => {
            let others: Vec<&syn::Ident> = all.iter().copied().filter(|p| *p != cursor).collect();
            let (text, typed) = (key(&others), key(&all));
            quote!(if #g::exec::is_text_key(<#cursor as #g::Output>::KEY) { #text } else { #typed })
        }
    }
}

fn output_impl(
    g: &TokenStream,
    generics: &syn::Generics,
    ty: &TokenStream,
    path: &str,
    kind: Kind,
    cursor: Option<&syn::Ident>,
) -> TokenStream {
    let key = key_expr(g, generics, path, cursor);
    let (impl_generics, _, where_clause) = generics.split_for_impl();
    let (name, field_type, scan, emit) = match kind {
        Kind::Object => (
            quote!(<Self as #g::Object>::type_name()),
            quote!(#g::FieldType::Object(registry.object::<Self>()?)),
            quote!(#g::exec::scan_object::<Self>(cx, has_set, begin, end, depth)),
            quote!(#g::exec::emit_set(self, cx, out, begin, end)),
        ),
        Kind::Union => (
            quote!(<Self as #g::Union>::union_name()),
            quote!(#g::FieldType::Union(registry.union::<Self>()?)),
            quote!(#g::exec::scan_union::<Self>(cx, has_set, begin, end, depth)),
            quote!(#g::exec::emit_union(self, cx, out, begin, end)),
        ),
    };
    quote! {
        impl #impl_generics #g::Output for #ty #where_clause {
            const FIXED: ::core::option::Option<usize> = ::core::option::Option::None;
            const CAN_BE_EMPTY: bool = false;
            const KEY: u64 = #key;
            fn type_name() -> ::std::borrow::Cow<'static, str> {
                #name
            }
            fn field_type(registry: &mut #g::Registry) -> ::core::result::Result<#g::FieldType, #g::exec::PsszError> {
                ::core::result::Result::Ok(#field_type)
            }
            fn scan(cx: &mut #g::Context<'_>, has_set: bool, begin: u32, end: u32, depth: u32)
                -> #g::Res<::core::option::Option<u64>>
            {
                #scan
            }
            fn emit(&self, cx: &mut #g::Context<'_>, out: &mut ::std::vec::Vec<u8>, begin: u32, end: u32) -> #g::Res<()> {
                #emit
            }
        }
    }
}

fn fields_signatures(g: &TokenStream) -> (TokenStream, TokenStream, TokenStream) {
    (
        quote! {
            fn slots(registry: &mut #g::Registry)
                -> ::core::result::Result<::std::vec::Vec<::core::option::Option<#g::Field>>, #g::exec::PsszError>
        },
        quote! {
            fn scan_slot(slot: usize, cx: &mut #g::Context<'_>, unit: u16, at: &mut u32, end: u32, depth: u32)
                -> #g::Res<#g::FieldScan>
        },
        quote! {
            fn emit_slot(&self, slot: usize, cx: &mut #g::Context<'_>, out: &mut ::std::vec::Vec<u8>, unit: u16,
                         at: &mut u32, record: &mut #g::RecordState) -> #g::Res<()>
        },
    )
}

pub fn derive(input: DeriveInput) -> syn::Result<TokenStream> {
    let opts = read_attrs(&input.attrs)?;
    let k = krate(&opts);
    let g = quote!(#k::graphql);
    let name = &input.ident;
    let fields = match &input.data {
        Data::Struct(s) => match &s.fields {
            Fields::Named(named) => &named.named,
            _ => return Err(syn::Error::new(input.span(), "GraphqlObject needs a struct with named fields")),
        },
        _ => return Err(syn::Error::new(input.span(), "GraphqlObject needs a struct with named fields")),
    };
    let mut generics = bounded(&input.generics, &g);
    // A flattened field's type supplies fields: say so, for a type parameter.
    for field in fields.iter() {
        if read_attrs(&field.attrs)?.flatten {
            let ty = &field.ty;
            generics.make_where_clause().predicates.push(syn::parse_quote!(#ty: #g::Fields));
        }
    }
    let (impl_generics, ty_generics, where_clause) = generics.split_for_impl();
    let type_name = name_expr(&opts, &name.to_string(), &input.generics, &g);
    if let Some(cursor) = &opts.cursor {
        if !input.generics.type_params().any(|p| p.ident == *cursor) {
            return Err(syn::Error::new(cursor.span(), "`cursor` names a type parameter of the type"));
        }
    }
    let type_description = option_tokens(&description_of(&opts, &input.attrs));

    // Each field: how many slots it takes, its schema entries, and its
    // handlers. A plain field is one slot; a flattened one, its type's slots.
    let mut slot_counts = Vec::new();
    let mut slots = Vec::new();
    let mut scan_steps = Vec::new();
    let mut emit_steps = Vec::new();
    let mut scan_arms = Vec::new();
    let mut emit_arms = Vec::new();
    let mut view_arms = Vec::new();
    let mut all_plain = !opts.complex;
    let mut flattened = false;
    for (index, field) in fields.iter().enumerate() {
        let field_opts = read_attrs(&field.attrs)?;
        let ident = field.ident.as_ref().expect("named");
        let ty = &field.ty;
        if field_opts.skip {
            all_plain = false;
            slot_counts.push(quote!(1usize));
            slots.push(quote!(out.push(::core::option::Option::None);));
            scan_steps.push(quote! {
                if slot == 0 { return ::core::result::Result::Err(#g::exec::NO_FIELD); }
                let slot = slot - 1;
            });
            emit_steps.push(quote! {
                if slot == 0 { return ::core::result::Result::Err(#g::exec::NO_FIELD); }
                let slot = slot - 1;
            });
            continue;
        }
        if field_opts.flatten {
            flattened = true;
            slot_counts.push(quote!(<#ty as #g::Fields>::SLOTS));
            slots.push(quote!(out.extend(<#ty as #g::Fields>::slots(registry)?);));
            scan_steps.push(quote! {
                if slot < <#ty as #g::Fields>::SLOTS {
                    return <#ty as #g::Fields>::scan_slot(slot, cx, unit, at, end, depth);
                }
                let slot = slot - <#ty as #g::Fields>::SLOTS;
            });
            emit_steps.push(quote! {
                if slot < <#ty as #g::Fields>::SLOTS {
                    return #g::Fields::emit_slot(&self.#ident, slot, cx, out, unit, at, record);
                }
                let slot = slot - <#ty as #g::Fields>::SLOTS;
            });
            continue;
        }
        let field_cost = field_opts.cost.unwrap_or(1);
        let cost = quote!(#g::FieldCost { cost: #field_cost, first: #g::exec::PageArg::NONE, last: #g::exec::PageArg::NONE });
        let description = option_tokens(&description_of(&field_opts, &field.attrs));
        let deprecation = option_tokens(&field_opts.deprecated);
        // What the field's signature has for its type: the type as written.
        let signed_type = field_opts.signature_as.clone().unwrap_or_else(|| type_text(ty));
        let field_name = field_opts.name.unwrap_or_else(|| camel(&ident.to_string()));
        // An id is a string in the response whatever the field holds: the
        // field's type, as the handlers see it, is `Id` of it.
        let (text, out_ty, value, view_emit) = if field_opts.id {
            all_plain = false;
            (
                text_signature(&[field_name.clone(), String::from("ID"), signed_type]),
                quote!(#g::exec::Id<'_, #ty>),
                quote!(&#g::exec::Id(&self.#ident)),
                quote!(#g::exec::emit_view_id::<#ty>),
            )
        } else {
            (
                text_signature(&[field_name.clone(), signed_type]),
                quote!(#ty),
                quote!(&self.#ident),
                quote!(#g::exec::emit_view_member::<#ty>),
            )
        };
        let signature = quote!(#g::exec::fold(#text, <#out_ty as #g::Output>::WIRE));
        slot_counts.push(quote!(1usize));
        slots.push(quote! {
            out.push(::core::option::Option::Some(#g::Field {
                name: ::std::string::String::from(#field_name),
                ty: <#out_ty as #g::Output>::field_type(registry)?,
                args: ::std::vec::Vec::new(),
                signature: #signature,
                description: #description,
                deprecation: #deprecation,
            }));
        });
        scan_steps.push(quote! {
            if slot == 0 { return #g::exec::scan_field::<#out_ty>(cx, unit, at, end, depth, 0, #signature, #cost); }
            let slot = slot - 1;
        });
        emit_steps.push(quote! {
            if slot == 0 { return #g::exec::emit_member(#value, cx, out, unit, at, record); }
            let slot = slot - 1;
        });
        scan_arms.push(quote!(#index => #g::exec::scan_field::<#out_ty>(cx, unit, at, end, depth, 0, #signature, #cost),));
        emit_arms.push(quote!(#index => #g::exec::emit_member(#value, cx, out, unit, at, record),));
        view_arms.push(quote! {
            #index => {
                let field: #k::PsszView<'_, #ty> =
                    view.try_field::<#index>().map_err(|_| #g::exec::STORED_ROW)?;
                #view_emit(field, cx, out, unit, at, record)
            }
        });
    }
    let count = fields.len();
    let (more_count, more_slots, scan_rest, emit_rest, scan_arm, emit_arm) = if opts.complex {
        (
            quote!(+ <Self as #g::Methods>::SLOTS),
            quote!(out.extend(<Self as #g::Methods>::slots(registry)?);),
            quote!(<Self as #g::Methods>::scan_slot(slot, cx, unit, at, end, depth)),
            quote!(<Self as #g::Methods>::emit_slot(self, slot, cx, out, unit, at, record)),
            quote!(slot if slot >= #count => <Self as #g::Methods>::scan_slot(slot - #count, cx, unit, at, end, depth),),
            quote!(slot if slot >= #count => <Self as #g::Methods>::emit_slot(self, slot - #count, cx, out, unit, at, record),),
        )
    } else {
        (
            quote!(),
            quote!(),
            quote!({ let _ = slot; ::core::result::Result::Err(#g::exec::NO_FIELD) }),
            quote!({ let _ = slot; ::core::result::Result::Err(#g::exec::NO_FIELD) }),
            quote!(),
            quote!(),
        )
    };
    // Without a flattened field the slots are the field indices: a `match`.
    let (scan_body, emit_body) = if flattened {
        (quote!(#(#scan_steps)* #scan_rest), quote!(#(#emit_steps)* #emit_rest))
    } else {
        (
            quote! {
                match slot {
                    #(#scan_arms)*
                    #scan_arm
                    _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
                }
            },
            quote! {
                match slot {
                    #(#emit_arms)*
                    #emit_arm
                    _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
                }
            },
        )
    };
    let (slots_sig, scan_sig, emit_sig) = fields_signatures(&g);
    let output =
        output_impl(&g, &generics, &quote!(#name #ty_generics), &name.to_string(), Kind::Object, opts.cursor.as_ref());
    // `#[graphql(view)]`: the type is also a field's value through a view
    // of its stored row (it needs `PsszView` derived, and no cap).
    if opts.view && flattened {
        return Err(syn::Error::new(input.span(), "a type read through views has no flattened field"));
    }
    // A field whose stored value may have no text keeps the row from being
    // copied whole.
    let splice_tys: Vec<&syn::Type> = fields.iter().map(|field| &field.ty).collect();
    let stored_width = if opts.view && all_plain && count > 0 {
        quote! {
            const STORED_WIDTH: usize = if <Self as #k::pssz_view::PsszField<#k::Pssz, 0>>::DWNC
                || <Self as #k::pssz::PsszPack<#k::Pssz>>::MAX_DYNAMIC_DATA.is_some()
                #(|| !<#splice_tys as #g::ViewOutput>::SPLICE)*
            {
                0
            } else {
                <Self as #k::pssz::PsszPack<#k::Pssz>>::OFFSET_WIDTH
            };
        }
    } else {
        quote!()
    };
    let view_impl = if opts.view {
        let methods = if opts.complex {
            quote! {
                slot if slot >= #count => {
                    // A method needs the object: the row is decoded.
                    let object = <Self as #k::pssz::PsszUnpack<#k::Pssz>>::pssz_unpack(view.bytes())
                        .map_err(|_| #g::exec::STORED_ROW)?;
                    <Self as #g::Methods>::emit_slot(&object, slot - #count, cx, out, unit, at, record)
                }
            }
        } else {
            quote!()
        };
        quote! {
            impl #impl_generics #g::ViewOutput for #name #ty_generics #where_clause {
                const VERBATIM: bool = false;
                fn emit_view(view: #k::PsszView<'_, Self>, cx: &mut #g::Context<'_>, out: &mut ::std::vec::Vec<u8>,
                             begin: u32, end: u32) -> #g::Res<()>
                {
                    #g::exec::emit_view_set::<Self>(view, cx, out, begin, end)
                }
            }
            impl #impl_generics #g::ViewFields for #name #ty_generics #where_clause {
                fn emit_view_slot(view: &#k::PsszView<'_, Self>, slot: usize, cx: &mut #g::Context<'_>,
                                  out: &mut ::std::vec::Vec<u8>, unit: u16, at: &mut u32,
                                  record: &mut #g::RecordState) -> #g::Res<()>
                {
                    match slot {
                        #(#view_arms)*
                        #methods
                        _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
                    }
                }
            }
        }
    } else {
        quote!()
    };
    Ok(quote! {
        #view_impl
        impl #impl_generics #g::Fields for #name #ty_generics #where_clause {
            const SLOTS: usize = 0usize #(+ #slot_counts)* #more_count;
            #stored_width
            #slots_sig {
                let mut out = ::std::vec::Vec::new();
                #(#slots)*
                #more_slots
                ::core::result::Result::Ok(out)
            }
            #[allow(unused_variables)]
            #scan_sig {
                #scan_body
            }
            #[allow(unused_variables)]
            #emit_sig {
                #emit_body
            }
        }
        impl #impl_generics #g::Object for #name #ty_generics #where_clause {
            fn type_name() -> ::std::borrow::Cow<'static, str> {
                #type_name
            }
            fn description() -> ::core::option::Option<::std::string::String> {
                #type_description
            }
        }
        #output
    })
}

pub fn derive_union(input: DeriveInput) -> syn::Result<TokenStream> {
    let opts = read_attrs(&input.attrs)?;
    let k = krate(&opts);
    let g = quote!(#k::graphql);
    let name = &input.ident;
    let Data::Enum(data) = &input.data else {
        return Err(syn::Error::new(input.span(), "GraphqlUnion needs an enum"));
    };
    let generics = bounded(&input.generics, &g);
    let (impl_generics, ty_generics, where_clause) = generics.split_for_impl();
    let type_name = name_expr(&opts, &name.to_string(), &input.generics, &g);
    let mut members = Vec::new();
    let mut scans = Vec::new();
    let mut indices = Vec::new();
    let mut emits = Vec::new();
    for (index, variant) in data.variants.iter().enumerate() {
        let ty = match &variant.fields {
            Fields::Unnamed(fields) if fields.unnamed.len() == 1 => &fields.unnamed[0].ty,
            _ => {
                return Err(syn::Error::new(
                    variant.span(),
                    "each variant of a GraphqlUnion holds one object: `Name(Type)`",
                ))
            }
        };
        let ident = &variant.ident;
        members.push(quote!(registry.object::<#ty>()?));
        scans.push(quote!(#index => #g::exec::scan_set::<#ty>(cx, begin, end, depth),));
        indices.push(quote!(Self::#ident(_) => #index,));
        emits.push(quote!(Self::#ident(value) => #g::exec::emit_set(value, cx, out, begin, end),));
    }
    let count = data.variants.len();
    if count == 0 || count > 255 {
        return Err(syn::Error::new(input.span(), "a GraphqlUnion has 1 to 255 variants"));
    }
    let output = output_impl(&g, &generics, &quote!(#name #ty_generics), &name.to_string(), Kind::Union, None);
    let type_description = option_tokens(&description_of(&opts, &input.attrs));
    Ok(quote! {
        impl #impl_generics #g::Union for #name #ty_generics #where_clause {
            const MEMBERS: usize = #count;
            fn union_name() -> ::std::borrow::Cow<'static, str> {
                #type_name
            }
            fn union_description() -> ::core::option::Option<::std::string::String> {
                #type_description
            }
            fn members(registry: &mut #g::Registry)
                -> ::core::result::Result<::std::vec::Vec<u32>, #g::exec::PsszError>
            {
                ::core::result::Result::Ok(::std::vec![#(#members),*])
            }
            fn scan_member(index: usize, cx: &mut #g::Context<'_>, begin: u32, end: u32, depth: u32)
                -> #g::Res<::core::option::Option<u64>>
            {
                match index {
                    #(#scans)*
                    _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
                }
            }
            fn index(&self) -> usize {
                match self {
                    #(#indices)*
                }
            }
            fn emit_member(&self, cx: &mut #g::Context<'_>, out: &mut ::std::vec::Vec<u8>, begin: u32, end: u32)
                -> #g::Res<()>
            {
                match self {
                    #(#emits)*
                }
            }
        }
        #output
    })
}

pub fn object(args: TokenStream, mut block: ItemImpl) -> syn::Result<TokenStream> {
    let mut opts = Opts::default();
    let args: syn::AttributeArgs = syn::parse::Parser::parse2(
        syn::punctuated::Punctuated::<NestedMeta, syn::Token![,]>::parse_terminated,
        args,
    )?
    .into_iter()
    .collect();
    read_nested(args, &mut opts)?;
    if block.trait_.is_some() {
        return Err(syn::Error::new(block.span(), "graphql_object goes on an inherent impl block"));
    }
    let k = krate(&opts);
    let g = quote!(#k::graphql);
    let self_ty = block.self_ty.clone();
    let ident = match &*self_ty {
        syn::Type::Path(p) => p.path.segments.last().map(|s| s.ident.to_string()).unwrap_or_default(),
        _ => return Err(syn::Error::new(self_ty.span(), "graphql_object needs a named type")),
    };

    // Another attribute macro on the block (it runs after this one). Such a
    // macro may rewrite the methods (async-graphql's gives each a context
    // parameter and a `Result`), so they cannot be called as written: this
    // one keeps a private copy of each resolver's body and calls that.
    let shared = block.attrs.iter().any(|a| {
        let name = a.path.segments.last().map(|s| s.ident.to_string()).unwrap_or_default();
        !matches!(name.as_str(), "allow" | "doc" | "cfg" | "warn" | "deny")
    });
    let mut copies = Vec::new();
    let mut slots = Vec::new();
    let mut scans = Vec::new();
    let mut emits = Vec::new();
    let mut slot = 0usize;
    for item in &mut block.items {
        let ImplItem::Method(method) = item else { continue };
        let method_opts = read_attrs(&method.attrs)?;
        // `#[pql(..)]` is ours alone. `#[graphql(..)]` stays when another
        // macro on the block reads it too (async-graphql's `#[Object]`).
        method.attrs.retain(|a| !a.path.is_ident("pql") && (shared || !a.path.is_ident("graphql")));
        // The same for the attributes of its parameters (`desc = ".."`),
        // which nothing else would take off.
        let mut arg_attr_descriptions = Vec::new();
        for input in method.sig.inputs.iter_mut() {
            if let FnArg::Typed(typed) = input {
                arg_attr_descriptions.push(read_attrs(&typed.attrs)?.desc);
                typed.attrs.retain(|a| !a.path.is_ident("pql") && (shared || !a.path.is_ident("graphql")));
            }
        }
        if method_opts.skip {
            continue;
        }
        let sig = &method.sig;
        let waits = sig.asyncness.is_some();
        if !matches!(sig.inputs.first(), Some(FnArg::Receiver(r)) if r.reference.is_some() && r.mutability.is_none()) {
            return Err(syn::Error::new(
                sig.span(),
                "a graphql_object method takes &self (mark a helper #[graphql(skip)] or move it to another impl block)",
            ));
        }
        let syn::ReturnType::Type(_, result) = &sig.output else {
            return Err(syn::Error::new(sig.span(), "a graphql_object method returns a value"));
        };
        let method_ident = &sig.ident;
        let field_name = method_opts.name.unwrap_or_else(|| camel(&method_ident.to_string()));
        let mut arg_entries = Vec::new();
        let mut arg_reads = Vec::new();
        let mut arg_checks = Vec::new();
        let mut arg_idents = Vec::new();
        let is_id = method_opts.id;
        let (out_ty, written) = if is_id {
            (quote!(#g::exec::Id<'_, #result>), quote!(&#g::exec::Id(&value)))
        } else {
            (quote!(#result), quote!(&value))
        };
        let mut text_parts = vec![field_name.clone(), type_text(result)];
        if is_id {
            text_parts.push(String::from("ID"));
        }
        let mut signature = quote!(<#out_ty as #g::Output>::WIRE);
        let (mut first_arg, mut last_arg) = (quote!(#g::exec::PageArg::NONE), quote!(#g::exec::PageArg::NONE));
        let method_cost = method_opts.cost.unwrap_or(1);
        // The method's description, and the arguments' from its bullets.
        let arg_names: Vec<(String, String)> = sig
            .inputs
            .iter()
            .skip(1)
            .filter_map(|input| match input {
                FnArg::Typed(typed) => match &*typed.pat {
                    Pat::Ident(pat) => {
                        let name = pat.ident.to_string();
                        let name = name.trim_start_matches("r#").to_string();
                        Some((name.clone(), camel(&name)))
                    }
                    _ => None,
                },
                FnArg::Receiver(_) => None,
            })
            .collect();
        let (description, mut arg_descriptions) = match (&method_opts.desc, doc_of(&method.attrs)) {
            (Some(desc), _) => (Some(desc.clone()), vec![None; arg_names.len()]),
            (None, Some(doc)) => lift_args(&doc, &arg_names),
            (None, None) => (None, vec![None; arg_names.len()]),
        };
        for (index, described) in arg_attr_descriptions.iter().enumerate() {
            if let (Some(described), Some(slot)) = (described, arg_descriptions.get_mut(index)) {
                *slot = Some(described.clone());
            }
        }
        let description = option_tokens(&description);
        let deprecation = option_tokens(&method_opts.deprecated);
        for (index, input) in sig.inputs.iter().skip(1).enumerate() {
            let FnArg::Typed(typed) = input else { unreachable!() };
            let Pat::Ident(pat) = &*typed.pat else {
                return Err(syn::Error::new(typed.pat.span(), "a graphql_object argument is a plain name"));
            };
            let ty = &typed.ty;
            if type_text(ty).contains("Context<") {
                return Err(syn::Error::new(
                    ty.span(),
                    "a resolver that takes a Context has no pql form: mark the method #[pql(skip)]",
                ));
            }
            let arg_name = camel(&pat.ident.to_string());
            let local = format_ident!("__arg{}", index);
            // `first` / `last`: an integer (of any width, or an optional
            // one) is this field's page size, read at its own width.
            match arg_name.as_str() {
                "first" => first_arg = quote!(#g::exec::PageArg::of::<#ty>(#index)),
                "last" => last_arg = quote!(#g::exec::PageArg::of::<#ty>(#index)),
                _ => (),
            }
            text_parts.push(arg_name.clone());
            text_parts.push(type_text(ty));
            signature = quote!(#g::exec::fold(#signature, <#ty as #g::Input>::WIRE));
            arg_entries.push(match arg_descriptions.get(index).cloned().flatten() {
                Some(text) => quote!(#g::exec::arg_described::<#ty>(#arg_name, #text, registry)?),
                None => quote!(#g::exec::arg_of::<#ty>(#arg_name, registry)?),
            });
            arg_reads.push(quote!(let #local: #ty = args.get(cx, #index)?;));
            arg_checks.push(quote!(let _: #ty = args.get(cx, #index)?;));
            arg_idents.push(local);
        }
        let arg_count = arg_idents.len();
        if arg_count > 32 {
            return Err(syn::Error::new(sig.span(), "a graphql_object method takes at most 32 arguments"));
        }
        let text = text_signature(&text_parts);
        let signature = quote!(#g::exec::fold(#text, #signature));
        let callee = if shared {
            let mut copy = method.clone();
            copy.sig.ident = format_ident!("__pql_{}", method_ident);
            copy.vis = syn::Visibility::Inherited;
            copy.attrs.retain(|a| a.path.is_ident("allow") || a.path.is_ident("cfg"));
            for input in copy.sig.inputs.iter_mut() {
                if let FnArg::Typed(typed) = input {
                    typed.attrs.clear();
                }
            }
            let ident = copy.sig.ident.clone();
            copies.push(copy);
            ident
        } else {
            method_ident.clone()
        };
        let call = if waits {
            quote!(#g::exec::now(self.#callee(#(#arg_idents),*))?)
        } else {
            quote!(self.#callee(#(#arg_idents),*))
        };
        slots.push(quote! {
            out.push(::core::option::Option::Some(#g::Field {
                name: ::std::string::String::from(#field_name),
                ty: <#out_ty as #g::Output>::field_type(registry)?,
                args: ::std::vec![#(#arg_entries),*],
                signature: #signature,
                description: #description,
                deprecation: #deprecation,
            }));
        });
        let cost = quote!(#g::FieldCost { cost: #method_cost, first: #first_arg, last: #last_arg });
        scans.push(quote! {
            #slot => {
                let __start = *at;
                let __scan = #g::exec::scan_field::<#out_ty>(cx, unit, at, end, depth, #arg_count, #signature, #cost)?;
                #g::exec::check_args(cx, unit, __start, |cx, args| {
                    let _ = (cx, args);
                    #(#arg_checks)*
                    ::core::result::Result::Ok(())
                });
                ::core::result::Result::Ok(__scan)
            }
        });
        emits.push(quote! {
            #slot => {
                let (length, args) = #g::exec::begin_call(cx, unit, at);
                #(#arg_reads)*
                let value: #result = #call;
                let begin = *at;
                *at += length;
                #g::exec::emit_value(#written, cx, out, begin, begin + length, record)
            }
        });
        slot += 1;
    }
    let count = slot;
    let generics = bounded(&block.generics, &g);
    let (impl_generics, _, where_clause) = generics.split_for_impl();
    let (slots_sig, scan_sig, emit_sig) = fields_signatures(&g);
    let body = quote! {
        const SLOTS: usize = #count;
        #slots_sig {
            let mut out = ::std::vec::Vec::new();
            #(#slots)*
            ::core::result::Result::Ok(out)
        }
        #scan_sig {
            match slot {
                #(#scans)*
                _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
            }
        }
        #emit_sig {
            match slot {
                #(#emits)*
                _ => ::core::result::Result::Err(#g::exec::NO_FIELD),
            }
        }
    };
    let generated = if opts.complex {
        quote!(impl #impl_generics #g::Methods for #self_ty #where_clause { #body })
    } else {
        let type_name = name_expr(&opts, &ident, &syn::Generics::default(), &g);
        let output = output_impl(&g, &generics, &quote!(#self_ty), &ident, Kind::Object, None);
        // The block is the type: its doc comment is the type's description.
        let type_description = option_tokens(&description_of(&opts, &block.attrs));
        quote! {
            impl #impl_generics #g::Fields for #self_ty #where_clause { #body }
            impl #impl_generics #g::Object for #self_ty #where_clause {
                fn type_name() -> ::std::borrow::Cow<'static, str> {
                    #type_name
                }
                fn description() -> ::core::option::Option<::std::string::String> {
                    #type_description
                }
            }
            #output
        }
    };
    let copies = if copies.is_empty() {
        quote!()
    } else {
        let (plain_generics, _, plain_where) = block.generics.split_for_impl();
        quote! {
            #[allow(non_snake_case, dead_code, clippy::too_many_arguments)]
            impl #plain_generics #self_ty #plain_where {
                #(#[doc(hidden)] #copies)*
            }
        }
    };
    Ok(quote! {
        #block
        #copies
        #generated
    })
}
