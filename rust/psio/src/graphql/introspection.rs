//! Introspection: `__schema` and `__type`, answered by the client.
//!
//! A service executes pql and knows no names, so it cannot say what its
//! types are called. The client can: it holds the service's [`GqlSchema`].
//! [`is_introspection`] tells a tool's introspection query (GraphiQL, a code
//! generator) from one for the service, and [`introspect`] answers it.
//!
//! The answer is made by this GraphQL layer run on itself. The types of the
//! specification's introspection schema (`__Schema`, `__Type`, `__Field`,
//! `__InputValue`, `__EnumValue`, `__Directive`) are Rust structs here with
//! the derives any service uses; the query is compiled against *their*
//! schema, executed in this process against values that read the service's
//! `GqlSchema`, and the response turned into JSON, as [`run`](super::run)
//! does.
//!
//! Two things make that work:
//!
//! * **The document is rewritten before it is compiled.** The compiler
//!   refuses root fields that start with `__` (to a service they are not
//!   fields at all), and answers `__typename` with the name of the type it
//!   compiles against — here the stand-in root, not the service's. So the
//!   root fields `__schema`, `__type` and `__typename` are renamed to the
//!   stand-in root's `schema_`, `type_` and `typename_`, each keeping its
//!   response key through an alias (`__schema: schema_ { ... }`), and
//!   fragments on the service's query type are moved to the stand-in root.
//!   Below the root nothing changes: the introspection types carry their
//!   specified names, so `__typename` inside them is right as compiled.
//! * **Nothing is built that is not selected.** `__Type` refers to itself
//!   (`ofType`, `fields { type }`, `possibleTypes`), and the types of a
//!   schema refer to each other in cycles, so a value tree of the whole
//!   schema would not end. A `__Type` value here is only a reference — the
//!   named type and the `NON_NULL` / `LIST` wrappers around it — and each of
//!   its fields is a method that reads the `GqlSchema` when the query
//!   selects it. How deep the answer goes is how deep the query goes, which
//!   the compiler and the executor bound (32 selection sets).
//!
//! What is said about the schema is answered from it: `description` of a
//! type, a field, an argument and a scalar, `isDeprecated` and
//! `deprecationReason` of a field (a deprecated field is listed only with
//! `fields(includeDeprecated: true)`, as the specification has it), and
//! `specifiedByURL` of a scalar. A schema loaded from bytes says nothing
//! until it is given its SDL ([`GqlSchema::describe`]).
//!
//! The schema model has objects, unions and scalars, so those are the kinds
//! reported; `enumValues`, `inputFields`, `interfaces` and the other fields
//! of kinds that do not exist answer what the specification says they do for
//! a type that is not of that kind. The introspection types themselves are
//! not listed in `types`.

use super::compile::{request_error, CompileError, Query, Variables};
use super::exec::{respond, Limits};
use super::parser::{self, Document, Fragment, OperationKind, Selection};
use super::schema::{schema_of, Arg, Field, FieldType, GqlSchema};
use super::text::{custom_scalars, object_name, union_name, BUILT_IN_SCALARS};
use crate::{graphql_object, GraphqlObject};
use std::sync::OnceLock;

/// The name of the stand-in root type (`Root` below).
const ROOT_TYPE: &str = "Query";

/// The stand-in root field a root introspection field is compiled as. The
/// names are those of the methods of `Root`.
fn root_field(name: &str) -> Option<&'static str> {
    match name {
        "__schema" => Some("schema_"),
        "__type" => Some("type_"),
        "__typename" => Some("typename_"),
        _ => None,
    }
}

// ── The introspection types ─────────────────────────────────────────────────

#[derive(Clone, Copy, PartialEq)]
enum Wrap {
    NonNull,
    List,
}

#[derive(Clone, Copy)]
enum Named<'a> {
    Scalar(&'a str),
    Object(u32),
    Union(u32),
}

/// `__Type`: a reference to a type of the service's schema. Every field is
/// a method (below), so holding one costs nothing and following one reads
/// the schema only as far as the query asks.
#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__Type", complex)]
struct TypeNode<'a> {
    #[graphql(skip)]
    schema: &'a GqlSchema,
    /// The wrappers around the named type, outermost first.
    #[graphql(skip)]
    wrappers: Vec<Wrap>,
    #[graphql(skip)]
    named: Named<'a>,
}

impl<'a> TypeNode<'a> {
    fn named(schema: &'a GqlSchema, named: Named<'a>) -> Self {
        Self { schema, wrappers: Vec::new(), named }
    }

    /// The type of a field: non-null unless it is an `Option`, and the same
    /// for the elements of a list.
    fn of_field(schema: &'a GqlSchema, mut ty: &'a FieldType) -> Self {
        let mut wrappers = Vec::new();
        let mut nullable = false;
        // A loop, not recursion: a decoded schema may wrap a type any number of times.
        let named = loop {
            match ty {
                FieldType::Option(inner) => {
                    nullable = true;
                    ty = inner;
                }
                FieldType::List(inner) => {
                    if !nullable {
                        wrappers.push(Wrap::NonNull);
                    }
                    wrappers.push(Wrap::List);
                    nullable = false;
                    ty = inner;
                }
                FieldType::Leaf { name, .. } => break Named::Scalar(name),
                FieldType::Object(index) => break Named::Object(*index),
                FieldType::Union(index) => break Named::Union(*index),
            }
        };
        if !nullable {
            wrappers.push(Wrap::NonNull);
        }
        Self { schema, wrappers, named }
    }

    /// The type of an argument: its GraphQL type text (`Int`, `[String!]`)
    /// read back, non-null on the outside unless the argument is optional.
    /// An argument's named type is always a scalar: the model has no input
    /// objects. Text that is not a type is reported as a scalar of that name.
    fn of_arg(schema: &'a GqlSchema, arg: &'a Arg) -> Self {
        let text = arg.type_name.trim();
        let required = !arg.optional;
        let parsed = (|| {
            let lists = text.bytes().take_while(|b| *b == b'[').count();
            let rest = text.get(lists..)?;
            let length = rest.bytes().take_while(|b| *b == b'_' || b.is_ascii_alphanumeric()).count();
            let (name, tail) = (rest.get(..length)?, rest.get(length..)?);
            if name.is_empty() || lists > 16 {
                return None;
            }
            let mut tail = tail.bytes().peekable();
            let named_non_null = tail.next_if_eq(&b'!').is_some();
            // Whether each list is non-null, innermost first, as the text closes them.
            let mut lists_non_null = Vec::with_capacity(lists);
            for _ in 0..lists {
                if tail.next() != Some(b']') {
                    return None;
                }
                lists_non_null.push(tail.next_if_eq(&b'!').is_some());
            }
            if tail.next().is_some() {
                return None;
            }
            let mut wrappers = Vec::new();
            for (depth, non_null) in lists_non_null.iter().rev().enumerate() {
                if *non_null || (depth == 0 && required) {
                    wrappers.push(Wrap::NonNull);
                }
                wrappers.push(Wrap::List);
            }
            if named_non_null || (lists == 0 && required) {
                wrappers.push(Wrap::NonNull);
            }
            Some((wrappers, name))
        })();
        let (wrappers, name) =
            parsed.unwrap_or_else(|| (if required { vec![Wrap::NonNull] } else { Vec::new() }, text));
        Self { schema, wrappers, named: Named::Scalar(name) }
    }

    /// Whether this is the named type itself, not a wrapper around it.
    fn bare(&self) -> bool {
        self.wrappers.is_empty()
    }
}

#[graphql_object(crate = "crate", complex)]
impl<'a> TypeNode<'a> {
    fn kind(&self) -> &'static str {
        match (self.wrappers.first(), self.named) {
            (Some(Wrap::NonNull), _) => "NON_NULL",
            (Some(Wrap::List), _) => "LIST",
            (None, Named::Scalar(_)) => "SCALAR",
            (None, Named::Object(_)) => "OBJECT",
            (None, Named::Union(_)) => "UNION",
        }
    }
    fn name(&self) -> Option<&'a str> {
        self.bare().then(|| match self.named {
            Named::Scalar(name) => name,
            Named::Object(index) => object_name(self.schema, index),
            Named::Union(index) => union_name(self.schema, index),
        })
    }
    fn description(&self) -> Option<&'a str> {
        if !self.bare() {
            return None;
        }
        match self.named {
            Named::Scalar(name) => self.schema.scalar_doc(name)?.description.as_deref(),
            Named::Object(index) => self.schema.objects.get(index as usize)?.description.as_deref(),
            Named::Union(index) => self.schema.unions.get(index as usize)?.description.as_deref(),
        }
    }
    #[graphql(name = "specifiedByURL")]
    fn specified_by_url(&self) -> Option<&'a str> {
        match self.named {
            Named::Scalar(name) if self.bare() => self.schema.scalar_doc(name)?.specified_by.as_deref(),
            _ => None,
        }
    }
    /// The fields of an object, in slot order; hidden slots are not fields.
    /// A deprecated field is among them only when `includeDeprecated` is true.
    fn fields(&self, include_deprecated: Option<bool>) -> Option<Vec<FieldNode<'a>>> {
        let all = include_deprecated == Some(true);
        let schema = self.schema;
        match self.named {
            Named::Object(index) if self.bare() => {
                let object = schema.objects.get(index as usize)?;
                let fields = object.slots.iter().flatten().filter(|field| all || field.deprecation.is_none());
                Some(fields.map(|field| FieldNode { schema, field }).collect())
            }
            _ => None,
        }
    }
    /// An object implements no interfaces (the model has none): an empty list.
    fn interfaces(&self) -> Option<Vec<TypeNode<'a>>> {
        (self.bare() && matches!(self.named, Named::Object(_))).then(Vec::new)
    }
    /// The member types of a union.
    fn possible_types(&self) -> Option<Vec<TypeNode<'a>>> {
        let schema = self.schema;
        match self.named {
            Named::Union(index) if self.bare() => {
                let union = schema.unions.get(index as usize)?;
                Some(union.members.iter().map(|member| TypeNode::named(schema, Named::Object(*member))).collect())
            }
            _ => None,
        }
    }
    fn enum_values(&self, include_deprecated: Option<bool>) -> Option<Vec<EnumValueNode>> {
        let _ = include_deprecated;
        None
    }
    fn input_fields(&self, include_deprecated: Option<bool>) -> Option<Vec<InputValueNode<'a>>> {
        let _ = include_deprecated;
        None
    }
    /// What a `NON_NULL` or a `LIST` wraps: this reference without its
    /// outermost wrapper.
    fn of_type(&self) -> Option<TypeNode<'a>> {
        let (_, inner) = self.wrappers.split_first()?;
        Some(TypeNode { schema: self.schema, wrappers: inner.to_vec(), named: self.named })
    }
}

#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__Field", complex)]
struct FieldNode<'a> {
    #[graphql(skip)]
    schema: &'a GqlSchema,
    #[graphql(skip)]
    field: &'a Field,
}

#[graphql_object(crate = "crate", complex)]
impl<'a> FieldNode<'a> {
    fn name(&self) -> &'a str {
        &self.field.name
    }
    fn description(&self) -> Option<&'a str> {
        self.field.description.as_deref()
    }
    fn args(&self, include_deprecated: Option<bool>) -> Vec<InputValueNode<'a>> {
        let _ = include_deprecated;
        self.field
            .args
            .iter()
            .map(|arg| InputValueNode::new(&arg.name, arg.description.as_deref(), TypeNode::of_arg(self.schema, arg)))
            .collect()
    }
    #[graphql(name = "type")]
    fn ty(&self) -> TypeNode<'a> {
        TypeNode::of_field(self.schema, &self.field.ty)
    }
    fn is_deprecated(&self) -> bool {
        self.field.deprecation.is_some()
    }
    fn deprecation_reason(&self) -> Option<&'a str> {
        self.field.deprecation.as_deref()
    }
}

/// `__InputValue`: an argument of a field or of a directive.
#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__InputValue")]
struct InputValueNode<'a> {
    name: &'a str,
    description: Option<&'a str>,
    #[graphql(name = "type")]
    ty: TypeNode<'a>,
    /// No argument has a default in the model: an optional argument that is
    /// left out is absent, not some value.
    default_value: Option<String>,
    is_deprecated: bool,
    deprecation_reason: Option<String>,
}

impl<'a> InputValueNode<'a> {
    fn new(name: &'a str, description: Option<&'a str>, ty: TypeNode<'a>) -> Self {
        Self { name, description, ty, default_value: None, is_deprecated: false, deprecation_reason: None }
    }
}

/// `__EnumValue`. The model has no enums, so there is never a value of this
/// type; it is here so that a query selecting `enumValues { ... }` compiles.
#[allow(dead_code)]
#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__EnumValue")]
struct EnumValueNode {
    name: String,
    description: Option<String>,
    is_deprecated: bool,
    deprecation_reason: Option<String>,
}

#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__Directive", complex)]
struct DirectiveNode<'a> {
    #[graphql(skip)]
    schema: &'a GqlSchema,
    name: &'static str,
    description: Option<&'static str>,
    locations: Vec<&'static str>,
    is_repeatable: bool,
}

#[graphql_object(crate = "crate", complex)]
impl<'a> DirectiveNode<'a> {
    /// `@skip` and `@include` each take `if: Boolean!`.
    fn args(&self, include_deprecated: Option<bool>) -> Vec<InputValueNode<'a>> {
        let _ = include_deprecated;
        let boolean = TypeNode { schema: self.schema, wrappers: vec![Wrap::NonNull], named: Named::Scalar("Boolean") };
        vec![InputValueNode::new("if", None, boolean)]
    }
}

#[derive(GraphqlObject)]
#[graphql(crate = "crate", name = "__Schema", complex)]
struct SchemaNode<'a> {
    #[graphql(skip)]
    schema: &'a GqlSchema,
}

/// Every scalar of the schema: GraphQL's own, then the service's.
fn scalars(schema: &GqlSchema) -> impl Iterator<Item = &str> {
    BUILT_IN_SCALARS.into_iter().chain(custom_scalars(schema))
}

#[graphql_object(crate = "crate", complex)]
impl<'a> SchemaNode<'a> {
    fn description(&self) -> Option<String> {
        None
    }
    /// The object types and the unions in schema order, then the scalars.
    fn types(&self) -> Vec<TypeNode<'a>> {
        let schema = self.schema;
        let objects = (0..schema.objects.len() as u32).map(Named::Object);
        let unions = (0..schema.unions.len() as u32).map(Named::Union);
        objects
            .chain(unions)
            .chain(scalars(schema).map(Named::Scalar))
            .map(|named| TypeNode::named(schema, named))
            .collect()
    }
    fn query_type(&self) -> TypeNode<'a> {
        TypeNode::named(self.schema, Named::Object(self.schema.query))
    }
    fn mutation_type(&self) -> Option<TypeNode<'a>> {
        self.schema.mutation.map(|index| TypeNode::named(self.schema, Named::Object(index)))
    }
    fn subscription_type(&self) -> Option<TypeNode<'a>> {
        None
    }
    /// The directives the compiler knows.
    fn directives(&self) -> Vec<DirectiveNode<'a>> {
        let directive = |name, description| DirectiveNode {
            schema: self.schema,
            name,
            description: Some(description),
            locations: vec!["FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT"],
            is_repeatable: false,
        };
        vec![
            directive("skip", "Leaves out the field or fragment when `if` is true."),
            directive("include", "Keeps the field or fragment only when `if` is true."),
        ]
    }
}

/// The stand-in query root. Its fields are what the root introspection
/// fields are renamed to (`root_field`); a name with a trailing underscore
/// cannot collide with them being asked for by a client, because
/// [`introspect`] only runs documents that select nothing else.
struct Root<'a> {
    schema: &'a GqlSchema,
}

#[graphql_object(crate = "crate", name = "Query")]
impl<'a> Root<'a> {
    #[graphql(name = "schema_")]
    fn schema(&self) -> SchemaNode<'a> {
        SchemaNode { schema: self.schema }
    }
    /// The type named `name`, if the schema has one.
    #[graphql(name = "type_")]
    fn ty(&self, name: String) -> Option<TypeNode<'a>> {
        let schema = self.schema;
        let named = if let Some(index) = schema.objects.iter().position(|object| object.name == name) {
            Named::Object(index as u32)
        } else if let Some(index) = schema.unions.iter().position(|union| union.name == name) {
            Named::Union(index as u32)
        } else {
            Named::Scalar(scalars(schema).find(|scalar| *scalar == name)?)
        };
        Some(TypeNode::named(schema, named))
    }
    /// `__typename` at the root: the name of the service's query type.
    #[graphql(name = "typename_")]
    fn typename(&self) -> &'a str {
        object_name(self.schema, self.schema.query)
    }
}

/// The schema of the introspection types: the same for every service.
fn meta_schema() -> Option<&'static GqlSchema> {
    static META: OnceLock<Option<GqlSchema>> = OnceLock::new();
    META.get_or_init(|| schema_of::<Root<'static>>().ok()).as_ref()
}

// ── The document ────────────────────────────────────────────────────────────

/// How many fragments may spread one another at the root before the
/// document is not taken for an introspection query.
const MAX_SPREADS: usize = 32;

/// Whether every root field under `selections` is an introspection field.
/// `found` is set when there is at least one.
///
/// The recursion is bounded: inline fragments nest as deep as the parser
/// lets them (64), and named fragments at most `MAX_SPREADS` (which also
/// stops a fragment that spreads itself).
fn only_introspection<'d>(
    doc: &'d Document,
    selections: &'d [Selection],
    spreading: &mut Vec<&'d str>,
    found: &mut bool,
) -> bool {
    selections.iter().all(|selection| match selection {
        Selection::Field(field) => {
            *found = true;
            root_field(&field.name).is_some()
        }
        Selection::InlineFragment { selection, .. } => only_introspection(doc, selection, spreading, found),
        Selection::FragmentSpread { name, .. } => {
            let Some(fragment) = doc.fragments.iter().find(|fragment| fragment.name == *name) else {
                return false;
            };
            if spreading.len() >= MAX_SPREADS || spreading.contains(&name.as_str()) {
                return false;
            }
            spreading.push(name);
            let only = only_introspection(doc, &fragment.selection, spreading, found);
            spreading.pop();
            only
        }
    })
}

/// A document is an introspection query when it has one operation, a query,
/// whose root fields are all `__schema`, `__type` or `__typename`.
fn document_is_introspection(doc: &Document) -> bool {
    let [operation] = doc.operations.as_slice() else {
        return false;
    };
    let mut found = false;
    operation.kind == OperationKind::Query
        && only_introspection(doc, &operation.selection, &mut Vec::new(), &mut found)
        && found
}

/// Renames the root introspection fields under `selections` to the fields of
/// the stand-in root, keeping each response key: a field with no alias gets
/// its own name as one. Inline fragments at the root are followed (their
/// nesting is bounded by the parser); a type condition naming the service's
/// query type becomes the stand-in root's name.
fn rewrite_root(selections: &mut [Selection], query_type: &str) {
    for selection in selections {
        match selection {
            Selection::Field(field) => {
                if let Some(stand_in) = root_field(&field.name) {
                    let name = std::mem::replace(&mut field.name, stand_in.into());
                    field.alias.get_or_insert(name);
                }
            }
            Selection::InlineFragment { type_condition, selection, .. } => {
                if type_condition.as_deref() == Some(query_type) {
                    *type_condition = Some(ROOT_TYPE.into());
                }
                rewrite_root(selection, query_type);
            }
            // The fragment it names is rewritten where it is defined.
            Selection::FragmentSpread { .. } => (),
        }
    }
}

fn rewrite(doc: &mut Document, query_type: &str) {
    for operation in &mut doc.operations {
        rewrite_root(&mut operation.selection, query_type);
    }
    // A fragment on the service's query type can only be spread at the root.
    for Fragment { type_condition, selection, .. } in &mut doc.fragments {
        if type_condition == query_type {
            *type_condition = ROOT_TYPE.into();
            rewrite_root(selection, query_type);
        }
    }
}

// ── The two functions ───────────────────────────────────────────────────────

/// Whether `text` is an introspection query: a document with one operation,
/// a query, whose root fields (through fragments) are all `__schema`,
/// `__type` or `__typename`. Such a query is answered by [`introspect`], not
/// sent to the service.
///
/// `false` for text that does not parse, for a document with several
/// operations, and for a query that mixes introspection with the service's
/// own fields (the compiler refuses that one, saying why).
pub fn is_introspection(text: &str) -> bool {
    parser::parse(text).is_ok_and(|doc| document_is_introspection(&doc))
}

/// The GraphQL response to the introspection query `text`, answered from
/// `schema`: `{"data":{...}}`, or `{"errors":[...]}` when the text is not a
/// valid introspection query.
pub fn introspect(schema: &GqlSchema, text: &str, variables: &Variables) -> String {
    let mut doc = match parser::parse(text) {
        Ok(doc) => doc,
        Err(e) => return request_error(&CompileError { message: e.message, pos: e.pos }.to_string()),
    };
    if !document_is_introspection(&doc) {
        return request_error(
            "Not an introspection query: one query that selects only \"__schema\", \"__type\" or \"__typename\".",
        );
    }
    let Some(meta) = meta_schema() else {
        return request_error("The introspection schema cannot be built.");
    };
    rewrite(&mut doc, object_name(schema, schema.query));
    let query = match Query::from_document(meta, &doc, None, variables, None) {
        Ok(query) => query,
        // The stand-in root's field names are an implementation detail:
        // an error names the fields as the query wrote them.
        Err(e) => {
            return request_error(
                &e.to_string()
                    .replace("\"schema_\"", "\"__schema\"")
                    .replace("\"type_\"", "\"__type\"")
                    .replace("\"typename_\"", "\"__typename\""),
            )
        }
    };
    let answer = respond(&Root { schema }, &query.pql, &Limits::default());
    query.response_json(meta, None, &answer).unwrap_or_else(|why| request_error(&why))
}
