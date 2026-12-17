//! A prepared query as Rust source: what a client compiles in so that it
//! ships no GraphQL parser.
//!
//! [`rust_module`] prepares a query text against a service's schema and
//! writes a module with
//!
//! * `PQL` and `SIGNATURE`: the prepared query, constant;
//! * `Variables`: one field per parameter, which packs a request's values
//!   (`request()` is the whole request body);
//! * `Data` and a struct per selection set: they mirror what the query
//!   selects, and decode the answer (`read()`), which is the PSSZ of that
//!   type. A nullable position is an `Option`.
//!
//! The module uses `psio::graphql::prepared` and the PSSZ derives, nothing
//! else. It is generated when the client is built — by the `pql_query!`
//! macro of the `psio-pql-macros` crate, or by a build script or a test
//! that calls this function — from the schema *bytes* the service
//! publishes, so the build fails when the text no longer compiles against
//! the service's schema, and a client built against an older schema is
//! refused by the service (answer `2`) instead of being misread.
//!
//! What a type is in Rust: `Int`, `UInt64` and `Int64` are the integer type
//! of their wire width (`u8` to `i64`, `u128`, `i128`, `psio::pssz::Uint256`),
//! `Float` `f32` or `f64`, `Boolean` `bool`, `String` and `ID` `String`, a
//! bounded string `psio::pssz::BoundedString<N>`, an enum its underlying
//! integer, a list a `Vec` (a bounded one `psio::pssz::BoundedList<T, N>`,
//! an array `[T; N]`), bytes given as an argument `Vec<u8>`. None of these
//! is named in [`Options::scalars`]: they are psio's own. Any other scalar (a record, a type with a text
//! form such as an account name) needs the Rust type it is in the
//! service's code, given in [`Options::scalars`]: its PSSZ is what is on
//! the wire. A scalar named there is that type wherever it appears.

use super::compile::{Query, Variables};
use super::exec::{ARGS, ON, SET, TYPENAME};
use super::schema::{FieldType, GqlSchema};
use super::text::arg_named_type;
use crate::pssz_schema_ir::{AnyType, AnyValue};
use std::fmt::Write;

/// How a module is written.
pub struct Options<'a> {
    /// The module's name.
    pub name: &'a str,
    /// The module's visibility: `pub`, `pub(crate)`, or nothing.
    pub visibility: &'a str,
    /// The Rust type of a GraphQL scalar, by the scalar's name:
    /// `("AccountNumber", "crate::AccountNumber")`. A path is written as it
    /// is, inside the module: begin it with `crate::` or `::`.
    pub scalars: &'a [(&'a str, &'a str)],
    /// The path of the psio crate: `::psio`.
    pub psio: &'a str,
}

impl Default for Options<'_> {
    fn default() -> Self {
        Self { name: "query", visibility: "pub", scalars: &[], psio: "::psio" }
    }
}

const KEYWORDS: &[&str] = &[
    "as", "break", "const", "continue", "else", "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let",
    "loop", "match", "mod", "move", "mut", "pub", "ref", "return", "static", "struct", "trait", "true", "type",
    "unsafe", "use", "where", "while", "async", "await", "dyn", "abstract", "become", "box", "do", "final", "macro",
    "override", "priv", "typeof", "unsized", "virtual", "yield", "try", "gen",
];

/// A response key or a variable name as a field name: `hasNextPage` is
/// `has_next_page`.
fn field_ident(name: &str) -> String {
    let mut out = String::new();
    let mut previous_lower = false;
    for c in name.trim_start_matches('_').chars() {
        if c.is_ascii_uppercase() {
            if previous_lower {
                out.push('_');
            }
            out.push(c.to_ascii_lowercase());
            previous_lower = false;
        } else {
            out.push(c);
            previous_lower = c.is_ascii_lowercase() || c.is_ascii_digit();
        }
    }
    if out.is_empty() || out.starts_with(|c: char| c.is_ascii_digit()) {
        out.insert(0, '_');
    }
    if matches!(out.as_str(), "self" | "super" | "crate" | "Self") {
        out.push('_');
    } else if KEYWORDS.contains(&out.as_str()) {
        out.insert_str(0, "r#");
    }
    out
}

/// A response key as part of a type name: `page_info` and `pageInfo` are
/// `PageInfo`.
fn type_ident(name: &str) -> String {
    let mut out = String::new();
    let mut upper = true;
    for c in name.chars() {
        if c == '_' {
            upper = true;
        } else if upper {
            out.push(c.to_ascii_uppercase());
            upper = false;
        } else {
            out.push(c);
        }
    }
    out
}

struct Generator<'a> {
    schema: &'a GqlSchema,
    options: &'a Options<'a>,
    units: &'a [u8],
    keys: &'a [String],
    key: usize,
    /// The structs and enums, in the order they are met.
    types: String,
    names: Vec<String>,
}

const MALFORMED: &str = "malformed pql";

impl Generator<'_> {
    fn unit(&self, at: usize) -> Result<u16, String> {
        self.units.get(2 * at..2 * at + 2).map(|b| u16::from_le_bytes([b[0], b[1]])).ok_or_else(|| MALFORMED.into())
    }

    fn mapped(&self, scalar: &str) -> Option<&str> {
        self.options.scalars.iter().find(|(name, _)| *name == scalar).map(|(_, path)| *path)
    }

    /// The Rust type whose PSSZ is the wire type `ty`, for the scalar `name`.
    fn wire_type(&self, name: &str, ty: &AnyType, depth: usize) -> Result<String, String> {
        let unknown = || {
            format!(
                "the scalar \"{name}\" has no Rust type this generator knows: name the type it is in the service's code (scalars: {name} = path::To::Type)"
            )
        };
        if depth > 64 {
            return Err(unknown());
        }
        let psio = self.options.psio;
        Ok(match &ty.value {
            AnyValue::Type(reference) => {
                let named = self.schema.ir.get(&reference.r#type).ok_or_else(unknown)?;
                self.wire_type(name, named, depth + 1)?
            }
            AnyValue::Int(int) => match (int.bits, int.isSigned) {
                (8, false) => "u8".into(),
                (16, false) => "u16".into(),
                (32, false) => "u32".into(),
                (64, false) => "u64".into(),
                (8, true) => "i8".into(),
                (16, true) => "i16".into(),
                (32, true) => "i32".into(),
                (64, true) => "i64".into(),
                (128, false) => "u128".into(),
                (128, true) => "i128".into(),
                (256, false) => format!("{psio}::pssz::Uint256"),
                _ => return Err(unknown()),
            },
            AnyValue::Float(float) => match (float.exp, float.mantissa) {
                (8, 24) => "f32".into(),
                (11, 53) => "f64".into(),
                _ => return Err(unknown()),
            },
            AnyValue::Custom(custom) => match (custom.id.as_str(), &custom.r#type.value) {
                ("bool", _) => "bool".into(),
                ("utf8", AnyValue::List(_)) => format!("::std::string::String"),
                ("utf8", AnyValue::BoundedList(list)) => format!("{psio}::pssz::BoundedString<{}>", list.maxCount),
                ("string", AnyValue::List(_)) => format!("{psio}::pssz::RawString"),
                ("string", AnyValue::BoundedList(list)) => format!("{psio}::pssz::BoundedRawString<{}>", list.maxCount),
                // Bytes: what `Vec<u8>`, `BoundedList<u8, N>` and `[u8; N]` are
                // where a value is given (an argument of `[Int!]`).
                ("hex", AnyValue::List(_)) => "::std::vec::Vec<u8>".into(),
                ("hex", AnyValue::BoundedList(list)) => format!("{psio}::pssz::BoundedList<u8, {}>", list.maxCount),
                ("hex", AnyValue::Array(array)) => format!("[u8; {}]", array.len),
                _ => return Err(unknown()),
            },
            AnyValue::Enum(named) => self.wire_type(name, &named.r#type, depth + 1)?,
            AnyValue::Option(inner) => format!("::core::option::Option<{}>", self.wire_type(name, &inner.r#type, depth + 1)?),
            AnyValue::List(inner) => format!("::std::vec::Vec<{}>", self.wire_type(name, &inner.r#type, depth + 1)?),
            AnyValue::BoundedList(inner) => {
                format!("{psio}::pssz::BoundedList<{}, {}>", self.wire_type(name, &inner.r#type, depth + 1)?, inner.maxCount)
            }
            AnyValue::Array(inner) => format!("[{}; {}]", self.wire_type(name, &inner.r#type, depth + 1)?, inner.len),
            _ => return Err(unknown()),
        })
    }

    /// The Rust type of a scalar: the one named for it, else the one its
    /// wire type is.
    fn scalar(&self, name: &str, ty: &AnyType) -> Result<String, String> {
        match self.mapped(name) {
            Some(path) => Ok(path.to_string()),
            None => self.wire_type(name, ty, 0),
        }
    }

    /// The Rust type of an argument whose GraphQL type is `type_name`
    /// (`[Filter!]`) and whose wire type is `ty`.
    fn argument(&self, type_name: &str, ty: &AnyType) -> Result<String, String> {
        let text = type_name.trim().trim_end_matches('!');
        if let Some(inner) = text.strip_prefix('[').and_then(|rest| rest.strip_suffix(']')) {
            let mut wire = ty;
            for _ in 0..64 {
                match &wire.value {
                    AnyValue::Type(reference) => {
                        wire = self.schema.ir.get(&reference.r#type).ok_or("pssz schema: unresolved named type")?;
                    }
                    AnyValue::List(list) => {
                        let nullable = !inner.trim().ends_with('!');
                        let (element, wire) = match (&list.r#type.value, nullable) {
                            (AnyValue::Option(inner_wire), true) => (true, &*inner_wire.r#type),
                            _ => (false, &*list.r#type),
                        };
                        let item = self.argument(inner, wire)?;
                        return Ok(if element {
                            format!("::std::vec::Vec<::core::option::Option<{item}>>")
                        } else {
                            format!("::std::vec::Vec<{item}>")
                        });
                    }
                    _ => break,
                }
            }
            // A list whose wire type is not a plain list (a bounded one):
            // as a scalar of its element's name.
        }
        self.scalar(arg_named_type(type_name), ty)
    }

    fn fresh_name(&mut self, wanted: String) -> String {
        let mut name = wanted.clone();
        let mut n = 2;
        while self.names.contains(&name) {
            name = format!("{wanted}{n}");
            n += 1;
        }
        self.names.push(name.clone());
        name
    }

    fn derives(&self) -> String {
        let psio = self.options.psio;
        let mut out = format!("    #[derive(Clone, Debug, PartialEq, {psio}::PsszPack, {psio}::PsszUnpack)]\n");
        if psio != "::psio" {
            let _ = writeln!(out, "    #[psio(crate = \"{psio}\")]");
        }
        out
    }

    /// The Rust type of a field of type `ty` whose selection is the units
    /// `[begin, end)`; `path` names the types made for it.
    fn field_type(&mut self, ty: &FieldType, begin: usize, end: usize, path: &str, depth: usize) -> Result<String, String> {
        Ok(match ty {
            FieldType::Leaf { name, wire } => self.scalar(name, wire)?,
            FieldType::Object(index) => self.set(*index, begin, end, path.to_string(), depth + 1)?,
            FieldType::Union(index) => self.union(*index, begin, end, path, depth + 1)?,
            FieldType::Option(inner) => {
                format!("::core::option::Option<{}>", self.field_type(inner, begin, end, path, depth)?)
            }
            FieldType::List(inner) => format!("::std::vec::Vec<{}>", self.field_type(inner, begin, end, path, depth)?),
        })
    }

    /// The enum for a union: a variant per member type, holding what is
    /// selected on it (nothing selected: an empty struct).
    fn union(&mut self, index: u32, begin: usize, end: usize, path: &str, depth: usize) -> Result<String, String> {
        let schema = self.schema;
        let union = schema.unions.get(index as usize).ok_or(MALFORMED)?;
        let name = self.fresh_name(path.to_string());
        let mut variants = String::new();
        let mut at = begin;
        for (member, object) in union.members.iter().enumerate() {
            let member_name = &schema.objects.get(*object as usize).ok_or(MALFORMED)?.name;
            let selected = at < end && usize::from(self.unit(at)? & 0x0FFF) == member;
            let ty = if selected {
                if self.unit(at)? & 0xF000 != ON {
                    return Err(MALFORMED.into());
                }
                let length = usize::from(self.unit(at + 1)?);
                at += 2 + length;
                if at > end {
                    return Err(MALFORMED.into());
                }
                self.set(*object, at - length, at, format!("{path}{}", type_ident(member_name)), depth + 1)?
            } else {
                let empty = self.fresh_name(format!("{path}{}", type_ident(member_name)));
                let derives = self.derives();
                let _ = writeln!(self.types, "    /// `{member_name}`: nothing is selected on it.\n{derives}    pub struct {empty} {{}}\n");
                empty
            };
            let _ = writeln!(variants, "        {}({ty}),", type_ident(member_name));
        }
        if at != end {
            return Err(MALFORMED.into());
        }
        let derives = self.derives();
        let _ = writeln!(self.types, "    /// One of the member types of `{}`.\n{derives}    pub enum {name} {{\n{variants}    }}\n", union.name);
        Ok(name)
    }

    /// The struct for the selection set `[begin, end)` on an object type.
    fn set(&mut self, object: u32, begin: usize, end: usize, path: String, depth: usize) -> Result<String, String> {
        if depth > 80 {
            return Err(MALFORMED.into());
        }
        let schema = self.schema;
        let object = schema.objects.get(object as usize).ok_or(MALFORMED)?;
        let name = self.fresh_name(path);
        let mut fields = String::new();
        let mut idents: Vec<String> = Vec::new();
        let mut at = begin;
        while at < end {
            let unit = self.unit(at)?;
            at += 1;
            let key = self.keys.get(self.key).ok_or("fewer keys than fields")?.clone();
            self.key += 1;
            let ident = field_ident(&key);
            if idents.contains(&ident) {
                return Err(format!("the response keys of \"{}\" give two fields the name `{ident}`: give one an alias", object.name));
            }
            idents.push(ident.clone());
            if unit & 0x0FFF == TYPENAME {
                let _ = writeln!(fields, "        pub {ident}: ::std::string::String,");
                continue;
            }
            let field = object.slots.get(usize::from(unit & 0x0FFF)).and_then(Option::as_ref).ok_or(MALFORMED)?;
            let length = if unit & SET != 0 {
                at += 1;
                usize::from(self.unit(at - 1)?)
            } else {
                0
            };
            if unit & ARGS != 0 {
                loop {
                    let arg = self.unit(at)?;
                    at += if (arg >> 8) & 3 == 1 { 2 } else { 1 };
                    if arg & 0x8000 != 0 {
                        break;
                    }
                }
            }
            if at + length > end {
                return Err(MALFORMED.into());
            }
            let ty = self.field_type(&field.ty, at, at + length, &format!("{name}{}", type_ident(&key)), depth)?;
            at += length;
            let _ = writeln!(fields, "        /// `{key}`\n        pub {ident}: {ty},");
        }
        let derives = self.derives();
        let _ = writeln!(self.types, "    /// What is selected on `{}`.\n{derives}    pub struct {name} {{\n{fields}    }}\n", object.name);
        Ok(name)
    }
}

fn rust_string(text: &str) -> String {
    format!("{text:?}")
}

/// The Rust source of a module for the query `text`, prepared against
/// `schema`. `bound` gives the variables that are not parameters their
/// values (see [`Query::prepare`]).
///
/// The result is one `mod` item. It refers to the psio crate (and to the
/// types named in [`Options::scalars`]) and to nothing else.
pub fn rust_module(
    schema: &GqlSchema,
    text: &str,
    operation: Option<&str>,
    bound: &Variables,
    options: &Options<'_>,
) -> Result<String, String> {
    let query = Query::prepare(schema, text, operation, bound, None).map_err(|e| e.to_string())?;
    let psio = options.psio;
    let unit_count = usize::from(u16::from_le_bytes([query.pql[4], query.pql[5]]));
    let mut generator = Generator {
        schema,
        options,
        units: &query.pql[8..8 + 2 * unit_count],
        keys: &query.keys,
        key: 0,
        types: String::new(),
        names: vec!["Variables".into()],
    };
    let root = if query.pql[2] == 1 { schema.mutation.ok_or(MALFORMED)? } else { schema.query };
    let data = generator.set(root, 0, unit_count, "Data".into(), 0)?;
    debug_assert_eq!(data, "Data");

    // The parameters: a field each, and how each is packed.
    let mut fields = String::new();
    let mut packs = String::new();
    let mut idents: Vec<String> = Vec::new();
    for parameter in &query.parameters {
        let ident = field_ident(&parameter.name);
        if idents.contains(&ident) {
            return Err(format!("two variables give the field `{ident}`"));
        }
        idents.push(ident.clone());
        let ty = generator.argument(&parameter.type_name, &parameter.ty)?;
        let must = parameter.required && parameter.default.is_none();
        let declared = format!("{}{}", parameter.type_name, if parameter.required { "!" } else { "" });
        let _ = writeln!(
            fields,
            "        /// `${}: {declared}`{}\n        pub {ident}: {},",
            parameter.name,
            match (must, parameter.default.is_some()) {
                (true, _) => "",
                (false, true) => ". `None`: its default.",
                (false, false) => ". `None`: not given.",
            },
            if must { ty.clone() } else { format!("::core::option::Option<{ty}>") },
        );
        let _ = writeln!(
            packs,
            "            {}",
            if must { format!("values.value(&self.{ident});") } else { format!("values.option(self.{ident}.as_ref());") }
        );
    }

    let mut out = String::new();
    let bytes: Vec<String> = query.pql.iter().map(u8::to_string).collect();
    let field_keys: Vec<String> = query.units.iter().zip(&query.keys).map(|(unit, key)| format!("({unit}, {})", rust_string(key))).collect();
    let _ = writeln!(out, "/// A prepared query (docs/pql.md), generated by `psio::graphql::codegen`:");
    let _ = writeln!(out, "///");
    let _ = writeln!(out, "/// ```graphql");
    for line in text.lines() {
        let _ = writeln!(out, "/// {line}");
    }
    let _ = writeln!(out, "/// ```");
    let _ = writeln!(out, "#[allow(dead_code, clippy::all)]");
    let _ = writeln!(out, "{} mod {} {{", options.visibility, options.name);
    let _ = writeln!(out, "    /// The query: constant for the schema it was prepared against.");
    let _ = writeln!(out, "    pub const PQL: &[u8] = &[{}];", bytes.join(", "));
    let _ = writeln!(out, "    /// What the query expects of the fields it uses: a service whose\n    /// definitions differ answers `OtherDefinitions`.");
    let _ = writeln!(out, "    pub const SIGNATURE: u64 = {:#018x};", query.signature);
    let _ = writeln!(out, "    /// The text it was prepared from.");
    let _ = writeln!(out, "    pub const TEXT: &str = {};", rust_string(text));
    let _ = writeln!(out, "    /// The unit index and the response key of each field: what the path\n    /// of a field error names.");
    let _ = writeln!(out, "    pub const FIELDS: &[(u32, &str)] = &[{}];", field_keys.join(", "));
    let _ = writeln!(out, "    /// How many parameters a request gives values for.");
    let _ = writeln!(out, "    pub const PARAMETERS: usize = {};\n", query.parameters.len());
    let _ = writeln!(out, "    /// The variables of one request.");
    let _ = writeln!(out, "    #[derive(Clone, Debug, PartialEq{})]", if query.parameters.iter().all(|p| !(p.required && p.default.is_none())) { ", Default" } else { "" });
    let _ = writeln!(out, "    pub struct Variables {{\n{fields}    }}\n");
    let _ = writeln!(out, "    impl Variables {{");
    let _ = writeln!(out, "        /// The values, as the bytes that follow the query in a request.");
    let _ = writeln!(out, "        pub fn values(&self) -> ::core::result::Result<::std::vec::Vec<u8>, &'static str> {{");
    let _ = writeln!(out, "            #[allow(unused_mut)]");
    let _ = writeln!(out, "            let mut values = {psio}::graphql::prepared::Values::new(PARAMETERS);");
    out.push_str(&packs);
    let _ = writeln!(out, "            values.finish()");
    let _ = writeln!(out, "        }}");
    let _ = writeln!(out, "        /// The request body: the signature, the query and the values.");
    let _ = writeln!(out, "        pub fn request(&self) -> ::core::result::Result<::std::vec::Vec<u8>, &'static str> {{");
    let _ = writeln!(out, "            ::core::result::Result::Ok({psio}::graphql::prepared::request(SIGNATURE, PQL, &self.values()?))");
    let _ = writeln!(out, "        }}");
    let _ = writeln!(out, "    }}\n");
    out.push_str(&generator.types);
    let _ = writeln!(out, "    /// What a service answered.");
    let _ = writeln!(out, "    pub type Answer = {psio}::graphql::prepared::Answer<Data>;\n");
    let _ = writeln!(out, "    /// Reads a service's answer to this query.");
    let _ = writeln!(out, "    pub fn read(answer: &[u8]) -> ::core::result::Result<Answer, &'static str> {{");
    let _ = writeln!(out, "        {psio}::graphql::prepared::read::<Data>(answer)");
    let _ = writeln!(out, "    }}\n");
    let _ = writeln!(out, "    /// Where a field error is, in response keys: `page.edges[2].node`.");
    let _ = writeln!(out, "    pub fn path(error: &{psio}::graphql::FieldError) -> ::std::string::String {{");
    let _ = writeln!(out, "        {psio}::graphql::prepared::path(FIELDS, error)");
    let _ = writeln!(out, "    }}");
    let _ = writeln!(out, "}}");
    Ok(out)
}
