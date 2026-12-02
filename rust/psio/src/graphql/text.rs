//! A schema and a compiled query, back as text.
//!
//! Both are client-side and need nothing but a [`GqlSchema`]:
//!
//! * [`to_graphql`] writes the GraphQL text of a compiled [`Query`]: the
//!   slots of its pql become field names again, its response keys become
//!   aliases, and its argument values become literals. Compiling that text
//!   gives the same pql and the same keys, so a query that was stored or
//!   sent as bytes can be shown, logged or edited.
//! * [`to_sdl`] writes the schema in GraphQL's schema definition language.
//!
//! Neither panics on any input: pql and keys may come from anywhere, so
//! every unit, heap offset and schema index is checked, and nesting is
//! bounded.

use super::compile::Query;
use super::exec::{ARGS, ON, PARAM_DEFAULT, PARAM_REQUIRED, SET, TYPENAME};
use super::schema::{Field, FieldType, GqlSchema};
use crate::pssz::dynamic::json::{pssz_to_json_within, CustomHandlers};
use crate::pssz::Pssz;
use crate::pssz_schema_ir::{AnyType, AnyValue, Member, Object};
use crate::IJson;

/// The scalars GraphQL itself defines: a schema uses them without declaring them.
pub(super) const BUILT_IN_SCALARS: [&str; 5] = ["Int", "Float", "String", "Boolean", "ID"];

/// What stands for a type index that is not in the schema. A schema built by
/// [`schema_of`](super::schema_of) has none; one decoded from bytes might.
pub(super) const INVALID_TYPE: &str = "__Invalid";

/// The deepest nesting of selection sets and type conditions [`to_graphql`]
/// follows. The compiler nests selection sets 33 deep at most, each possibly
/// under a type condition; garbled pql can claim more (a few units per
/// level), and the walk is recursive, so it stops here.
const MAX_NESTING: usize = 72;

/// `[_A-Za-z][_0-9A-Za-z]*`
fn is_name(text: &str) -> bool {
    let mut bytes = text.bytes();
    matches!(bytes.next(), Some(b) if b == b'_' || b.is_ascii_alphabetic())
        && bytes.all(|b| b == b'_' || b.is_ascii_alphanumeric())
}

pub(super) fn object_name(schema: &GqlSchema, index: u32) -> &str {
    schema.objects.get(index as usize).map_or(INVALID_TYPE, |object| object.name.as_str())
}

pub(super) fn union_name(schema: &GqlSchema, index: u32) -> &str {
    schema.unions.get(index as usize).map_or(INVALID_TYPE, |union| union.name.as_str())
}

/// The named type of an argument's GraphQL type: `String` of `[String!]`.
pub(super) fn arg_named_type(type_name: &str) -> &str {
    type_name.trim_matches(|c: char| matches!(c, '[' | ']' | '!') || c.is_whitespace())
}

/// The scalars of a schema that GraphQL does not define: the distinct leaf
/// names of its fields and arguments, in the order they first appear.
pub(super) fn custom_scalars(schema: &GqlSchema) -> Vec<&str> {
    let mut names: Vec<&str> = Vec::new();
    // Whether `name` is a scalar to declare that is not in `names` yet.
    let is_new = |name: &str, names: &[&str]| {
        !name.is_empty()
            && !BUILT_IN_SCALARS.contains(&name)
            && !names.contains(&name)
            && !schema.objects.iter().any(|object| object.name == name)
            && !schema.unions.iter().any(|union| union.name == name)
    };
    for field in schema.objects.iter().flat_map(|object| object.slots.iter().flatten()) {
        // A loop, not recursion: a decoded schema may wrap a type any number of times.
        let mut ty = &field.ty;
        while let FieldType::Option(inner) | FieldType::List(inner) = ty {
            ty = inner;
        }
        if let FieldType::Leaf { name, .. } = ty {
            if is_new(name, &names) {
                names.push(name);
            }
        }
        for arg in &field.args {
            let name = arg_named_type(&arg.type_name);
            if is_new(name, &names) {
                names.push(name);
            }
        }
    }
    names
}

// ── SDL ─────────────────────────────────────────────────────────────────────

/// A field's type as GraphQL writes it: non-null unless it is an `Option`,
/// and the same for the elements of a list.
fn sdl_type(schema: &GqlSchema, mut ty: &FieldType, out: &mut String) {
    // The closers of the lists that are open, outermost first.
    let mut closers: Vec<&str> = Vec::new();
    let mut nullable = false;
    loop {
        let name = match ty {
            FieldType::Option(inner) => {
                nullable = true;
                ty = inner;
                continue;
            }
            FieldType::List(inner) => {
                out.push('[');
                closers.push(if nullable { "]" } else { "]!" });
                nullable = false;
                ty = inner;
                continue;
            }
            FieldType::Leaf { name, .. } => name.as_str(),
            FieldType::Object(index) => object_name(schema, *index),
            FieldType::Union(index) => union_name(schema, *index),
        };
        out.push_str(name);
        if !nullable {
            out.push('!');
        }
        break;
    }
    for closer in closers.iter().rev() {
        out.push_str(closer);
    }
}

/// The schema in GraphQL's schema definition language.
///
/// In order: a `schema { .. }` block when the roots are not the types named
/// `Query` and `Mutation`; a `scalar` for each leaf name GraphQL does not
/// define, in order of first use; each object type in schema order with its
/// fields in slot order (hidden slots are left out); each union. The text
/// depends on the schema alone, so equal schemas give equal text.
pub fn to_sdl(schema: &GqlSchema) -> String {
    let mut out = String::new();
    let query = object_name(schema, schema.query);
    let mutation = schema.mutation.map(|index| object_name(schema, index));
    // Without a `schema` block the roots are found by name, so one is needed
    // when a root has another name, and when a type that is not the mutation
    // root is named `Mutation`.
    let by_name = query == "Query"
        && match mutation {
            Some(name) => name == "Mutation",
            None => !schema.objects.iter().any(|object| object.name == "Mutation"),
        };
    if !by_name {
        out.push_str("schema {\n  query: ");
        out.push_str(query);
        if let Some(mutation) = mutation {
            out.push_str("\n  mutation: ");
            out.push_str(mutation);
        }
        out.push_str("\n}\n\n");
    }
    for scalar in custom_scalars(schema) {
        out.push_str("scalar ");
        out.push_str(scalar);
        out.push_str("\n\n");
    }
    for object in &schema.objects {
        out.push_str("type ");
        out.push_str(&object.name);
        if object.slots.iter().flatten().next().is_none() {
            // `type X {}` is not SDL; a type with no fields is written bare.
            out.push_str("\n\n");
            continue;
        }
        out.push_str(" {\n");
        for field in object.slots.iter().flatten() {
            out.push_str("  ");
            out.push_str(&field.name);
            if !field.args.is_empty() {
                out.push('(');
                for (i, arg) in field.args.iter().enumerate() {
                    if i > 0 {
                        out.push_str(", ");
                    }
                    out.push_str(&arg.name);
                    out.push_str(": ");
                    out.push_str(&arg.type_name);
                    if !arg.optional {
                        out.push('!');
                    }
                }
                out.push(')');
            }
            out.push_str(": ");
            sdl_type(schema, &field.ty, &mut out);
            out.push('\n');
        }
        out.push_str("}\n\n");
    }
    for union in &schema.unions {
        out.push_str("union ");
        out.push_str(&union.name);
        for (i, member) in union.members.iter().enumerate() {
            out.push_str(if i == 0 { " = " } else { " | " });
            out.push_str(object_name(schema, *member));
        }
        out.push_str("\n\n");
    }
    // One newline at the end, not two.
    while out.ends_with("\n\n") {
        out.pop();
    }
    out
}

// ── pql to GraphQL ──────────────────────────────────────────────────────────

/// Where a JSON value being written as a GraphQL literal is, in its type:
/// what the next value in an object or a list is a value of.
enum Inside<'a> {
    /// An object: the members of its type, when it is a record.
    Object(Option<&'a [Member]>),
    /// A list whose elements have one type.
    List(Option<&'a AnyType>),
    /// A tuple: the types of its elements, and the next one's index.
    Tuple(&'a [Box<AnyType>], usize),
}

/// The type a value of `ty` is written as: through aliases, optionals and
/// boxes, none of which the text shows.
fn written_type<'a>(schema: &'a GqlSchema, ty: Option<&'a AnyType>) -> Option<&'a AnyType> {
    let mut ty = ty?;
    for _ in 0..64 {
        ty = schema.ir.resolve(ty).ok()?;
        match &ty.value {
            AnyValue::Option(inner) => ty = &inner.r#type,
            AnyValue::Custom(custom) if custom.id == "box" => ty = &custom.r#type,
            _ => return Some(ty),
        }
    }
    None
}

/// The JSON text `json`, a value of the type `ty`, as a GraphQL literal:
/// an object's member names are written bare, and so is the name of an
/// enum's value (`RED`, not `"RED"`: an enum literal is what GraphQL
/// takes for an enum), and an integer that I-JSON writes as a string (one
/// past 2^53) is an integer again. Everything else is as JSON has it.
fn graphql_value(schema: &GqlSchema, ty: &AnyType, json: &str, out: &mut String) -> Result<(), String> {
    let malformed = || String::from("an argument value that is not JSON");
    let bytes = json.as_bytes();
    let mut inside: Vec<Inside<'_>> = Vec::new();
    // The type of the value that comes next.
    let mut expect = written_type(schema, Some(ty));
    let mut key_next = false;
    let mut at = 0;
    while let Some(byte) = bytes.get(at) {
        match byte {
            b'"' => {
                let start = at;
                at += 1;
                loop {
                    match bytes.get(at) {
                        None => return Err(malformed()),
                        Some(b'\\') => at += 2,
                        Some(b'"') => break,
                        Some(_) => at += 1,
                    }
                }
                at += 1;
                let text = json.get(start..at).ok_or_else(malformed)?;
                let name = &text[1..text.len() - 1];
                if key_next {
                    if !is_name(name) {
                        return Err(format!("an argument has a member named {text}, which GraphQL cannot write"));
                    }
                    out.push_str(name);
                    key_next = false;
                    expect = match inside.last() {
                        Some(Inside::Object(Some(members))) => {
                            written_type(schema, members.iter().find(|member| member.name == name).map(|m| &*m.r#type))
                        }
                        _ => None,
                    };
                } else if matches!(expect.map(|ty| &ty.value), Some(AnyValue::Enum(named)) if is_enum_literal(name) && named.members.iter().any(|member| member.name == name))
                {
                    out.push_str(name);
                } else if matches!(expect.map(|ty| &ty.value), Some(AnyValue::Int(_))) && is_integer(name) {
                    // I-JSON has an integer past 2^53 as a string; GraphQL
                    // has it as the integer it is.
                    out.push_str(name);
                } else {
                    out.push_str(text);
                }
            }
            b'{' | b'[' => {
                let record = *byte == b'{';
                inside.push(match (record, expect.map(|ty| &ty.value)) {
                    (true, Some(AnyValue::Struct(crate::pssz_schema_ir::Struct { members, .. }) | AnyValue::Object(Object { members, .. }))) => {
                        Inside::Object(Some(members))
                    }
                    (true, _) => Inside::Object(None),
                    (false, Some(AnyValue::List(list))) => Inside::List(Some(&list.r#type)),
                    (false, Some(AnyValue::BoundedList(list))) => Inside::List(Some(&list.r#type)),
                    (false, Some(AnyValue::Array(array))) => Inside::List(Some(&array.r#type)),
                    (false, Some(AnyValue::Tuple(tuple))) => Inside::Tuple(&tuple.members, 0),
                    (false, _) => Inside::List(None),
                });
                key_next = record;
                expect = element_type(schema, inside.last_mut());
                out.push(char::from(*byte));
                at += 1;
            }
            b'}' | b']' => {
                inside.pop();
                key_next = false;
                expect = None;
                out.push(char::from(*byte));
                at += 1;
            }
            b',' => {
                key_next = matches!(inside.last(), Some(Inside::Object(_)));
                expect = element_type(schema, inside.last_mut());
                out.push_str(", ");
                at += 1;
            }
            b':' => {
                out.push_str(": ");
                at += 1;
            }
            _ => {
                let start = at;
                while bytes.get(at).is_some_and(|b| !matches!(b, b'"' | b'{' | b'}' | b'[' | b']' | b',' | b':')) {
                    at += 1;
                }
                out.push_str(json.get(start..at).ok_or_else(malformed)?.trim());
            }
        }
    }
    Ok(())
}

/// The type of the next element of the list or tuple a value is in (an
/// object's next value has the type its key says).
fn element_type<'a>(schema: &'a GqlSchema, inside: Option<&mut Inside<'a>>) -> Option<&'a AnyType> {
    match inside? {
        Inside::Object(_) => None,
        Inside::List(element) => written_type(schema, *element),
        Inside::Tuple(members, next) => {
            *next += 1;
            written_type(schema, members.get(*next - 1).map(|member| &**member))
        }
    }
}

/// `-?[0-9]+`
fn is_integer(text: &str) -> bool {
    let digits = text.strip_prefix('-').unwrap_or(text);
    !digits.is_empty() && digits.bytes().all(|b| b.is_ascii_digit())
}

/// A name GraphQL reads as an enum value: a name that is not `true`,
/// `false` or `null`.
fn is_enum_literal(name: &str) -> bool {
    is_name(name) && !matches!(name, "true" | "false" | "null")
}

#[derive(Clone, Copy)]
enum Composite {
    Object(u32),
    Union(u32),
}

fn composite_of(mut ty: &FieldType) -> Option<Composite> {
    loop {
        match ty {
            FieldType::Leaf { .. } => return None,
            FieldType::Object(index) => return Some(Composite::Object(*index)),
            FieldType::Union(index) => return Some(Composite::Union(*index)),
            FieldType::Option(inner) | FieldType::List(inner) => ty = inner,
        }
    }
}

const MALFORMED: &str = "malformed pql";

struct Writer<'a> {
    schema: &'a GqlSchema,
    units: &'a [u8],
    heap: &'a [u8],
    keys: &'a [String],
    key: usize,
    handlers: Option<&'a CustomHandlers>,
    out: String,
    limits: crate::pssz::dynamic::ReadLimits,
    /// The parameter table, and per parameter the argument that first uses
    /// it: its type is the parameter's.
    parameters: &'a [u8],
    used: Vec<Option<&'a super::schema::Arg>>,
    names: &'a [super::compile::Parameter],
}

impl<'a> Writer<'a> {
    /// The unit at `*at`, which must be inside the set that ends at `end`.
    fn next(&self, at: &mut usize, end: usize) -> Result<u16, String> {
        if *at >= end {
            return Err(MALFORMED.into());
        }
        let bytes = self.units.get(2 * *at..2 * *at + 2).ok_or(MALFORMED)?;
        *at += 1;
        Ok(u16::from_le_bytes([bytes[0], bytes[1]]))
    }

    fn indent(&mut self, depth: usize) {
        for _ in 0..depth {
            self.out.push_str("  ");
        }
    }

    /// Writes the next response key as an alias, unless it is `name`.
    fn alias(&mut self, name: &str) -> Result<(), String> {
        let key = self.keys.get(self.key).ok_or("fewer keys than fields")?;
        self.key += 1;
        if key != name {
            if !is_name(key) {
                return Err(format!("the response key {key:?} is not a GraphQL name"));
            }
            self.out.push_str(key);
            self.out.push_str(": ");
        }
        Ok(())
    }

    /// The selection set `[begin, end)` on an object type, as `{ ... }`.
    fn set(&mut self, object: u32, begin: usize, end: usize, depth: usize) -> Result<(), String> {
        if depth > MAX_NESTING {
            return Err("selection sets nested too deeply".into());
        }
        if begin >= end {
            return Err("an empty selection set".into());
        }
        let schema = self.schema;
        let object = schema.objects.get(object as usize).ok_or(MALFORMED)?;
        self.out.push_str("{\n");
        let mut at = begin;
        while at < end {
            let unit = self.next(&mut at, end)?;
            if unit & 0xC000 != 0 {
                return Err(MALFORMED.into());
            }
            self.indent(depth + 1);
            if unit & 0x0FFF == TYPENAME {
                if unit & (SET | ARGS) != 0 {
                    return Err(MALFORMED.into());
                }
                self.alias("__typename")?;
                self.out.push_str("__typename\n");
                continue;
            }
            let field = object.slots.get(usize::from(unit & 0x0FFF)).and_then(Option::as_ref).ok_or("no such field")?;
            self.alias(&field.name)?;
            self.out.push_str(&field.name);
            let child = composite_of(&field.ty);
            if child.is_some() != (unit & SET != 0) {
                return Err("a selection set exactly where a field is an object".into());
            }
            let length = if unit & SET != 0 { usize::from(self.next(&mut at, end)?) } else { 0 };
            if unit & ARGS != 0 {
                self.arguments(field, &mut at, end)?;
            } else if field.args.iter().any(|arg| !arg.optional) {
                return Err("a required argument is missing".into());
            }
            if length > end - at {
                return Err("a selection set longer than its parent".into());
            }
            match child {
                Some(Composite::Object(index)) => {
                    self.out.push(' ');
                    self.set(index, at, at + length, depth + 1)?;
                }
                Some(Composite::Union(index)) => {
                    self.out.push(' ');
                    self.union(index, at, at + length, depth + 1)?;
                }
                None => (),
            }
            at += length;
            self.out.push('\n');
        }
        self.indent(depth);
        self.out.push('}');
        Ok(())
    }

    /// The selection `[begin, end)` on a union: one `... on Member { ... }`
    /// per block. The compiler copies what was selected on the union itself
    /// (`__typename`) into every member, so writing each member's set in
    /// full says the same thing.
    fn union(&mut self, union: u32, begin: usize, end: usize, depth: usize) -> Result<(), String> {
        if depth > MAX_NESTING {
            return Err("selection sets nested too deeply".into());
        }
        if begin >= end {
            return Err("an empty selection set".into());
        }
        let schema = self.schema;
        let union = schema.unions.get(union as usize).ok_or(MALFORMED)?;
        self.out.push_str("{\n");
        let mut last: Option<usize> = None;
        let mut at = begin;
        while at < end {
            let unit = self.next(&mut at, end)?;
            let index = usize::from(unit & 0x0FFF);
            if unit & 0xF000 != ON || last.is_some_and(|last| index <= last) {
                return Err("a union needs one type condition per member, in order".into());
            }
            last = Some(index);
            let member = *union.members.get(index).ok_or("no such member of the union")?;
            let length = usize::from(self.next(&mut at, end)?);
            if length > end - at {
                return Err("a selection set longer than its parent".into());
            }
            self.indent(depth + 1);
            self.out.push_str("... on ");
            self.out.push_str(&schema.objects.get(member as usize).ok_or(MALFORMED)?.name);
            self.out.push(' ');
            self.set(member, at, at + length, depth + 1)?;
            self.out.push('\n');
            at += length;
        }
        self.indent(depth);
        self.out.push('}');
        Ok(())
    }

    /// The argument units at `*at`, as `(name: value, ...)`.
    fn arguments(&mut self, field: &'a Field, at: &mut usize, end: usize) -> Result<(), String> {
        let schema = self.schema;
        let mut given = 0u32;
        self.out.push('(');
        loop {
            let unit = self.next(at, end)?;
            let index = (unit >> 10) & 31;
            let arg = field.args.get(usize::from(index)).ok_or("no such argument")?;
            if given & (1 << index) != 0 {
                return Err("an argument given twice".into());
            }
            if given != 0 {
                self.out.push_str(", ");
            }
            given |= 1 << index;
            self.out.push_str(&arg.name);
            self.out.push_str(": ");
            match (unit >> 8) & 3 {
                0 => {
                    // The compiler puts a value in the unit only for an
                    // integer type; for any other the text would not compile.
                    let wire = schema.ir.wire(&arg.ty).map_err(|e| e.to_string())?;
                    if !matches!(&wire.value, AnyValue::Int(int) if int.bits >= 8 && int.bits <= 64) {
                        return Err("an immediate for an argument that is not an integer".into());
                    }
                    self.out.push_str(&(unit & 0xFF).to_string());
                }
                1 => {
                    let offset = usize::from(self.next(at, end)?);
                    self.heap_value(&arg.ty, offset)?;
                }
                2 if arg.optional => self.out.push_str("null"),
                2 => return Err("null for an argument that is not optional".into()),
                _ => {
                    let number = usize::from(unit & 0xFF);
                    let first = self.used.get_mut(number).ok_or("no such parameter")?;
                    match first {
                        Some(first) if first.ty != arg.ty || first.type_name != arg.type_name => {
                            return Err("a parameter given to arguments of different types".into())
                        }
                        Some(_) => (),
                        None => *first = Some(arg),
                    }
                    self.out.push('$');
                    self.parameter_name(number)?;
                }
            }
            if unit & 0x8000 != 0 {
                break;
            }
        }
        if field.args.iter().enumerate().any(|(index, arg)| !arg.optional && given & (1 << index) == 0) {
            return Err("a required argument is missing".into());
        }
        self.out.push(')');
        Ok(())
    }

    /// The name of parameter `number`: the one the query was prepared
    /// with, or `p<number>` when the names are not known.
    fn parameter_name(&mut self, number: usize) -> Result<(), String> {
        match self.names.get(number) {
            Some(parameter) if !is_name(&parameter.name) => {
                return Err(format!("the parameter name {:?} is not a GraphQL name", parameter.name))
            }
            Some(parameter) => self.out.push_str(&parameter.name),
            None => self.out.push_str(&format!("p{number}")),
        }
        Ok(())
    }

    /// The definitions of the parameters, as `($a: Int!, $b: String = "x") `.
    /// The body is written already: what uses a parameter says its type.
    fn definitions(&mut self) -> Result<String, String> {
        let body = std::mem::take(&mut self.out);
        self.out.push('(');
        for number in 0..self.used.len() {
            let arg = self.used[number].ok_or("a parameter that no argument uses")?;
            let entry = &self.parameters[4 * number..4 * number + 4];
            let flags = u16::from_le_bytes([entry[0], entry[1]]);
            if flags & !(PARAM_REQUIRED | PARAM_DEFAULT) != 0 {
                return Err(MALFORMED.into());
            }
            if number > 0 {
                self.out.push_str(", ");
            }
            self.out.push('$');
            self.parameter_name(number)?;
            self.out.push_str(": ");
            self.out.push_str(&arg.type_name);
            if flags & PARAM_REQUIRED != 0 {
                self.out.push('!');
            } else if !arg.optional && flags & PARAM_DEFAULT == 0 {
                return Err("a parameter that may be null for an argument that is required".into());
            }
            if flags & PARAM_DEFAULT != 0 {
                self.out.push_str(" = ");
                self.heap_value(&arg.ty, usize::from(u16::from_le_bytes([entry[2], entry[3]])))?;
            } else if entry[2..] != [0, 0] {
                return Err(MALFORMED.into());
            }
        }
        self.out.push_str(") ");
        Ok(std::mem::replace(&mut self.out, body))
    }

    /// The value at `offset` in the heap — the PSSZ of `ty`, after a u16
    /// byte count unless the type has a fixed size — as a GraphQL literal.
    fn heap_value(&mut self, ty: &crate::pssz_schema_ir::AnyType, offset: usize) -> Result<(), String> {
        let outside = "an argument value outside the heap";
        let schema = self.schema;
        let layout = crate::pssz::dynamic::layout::<Pssz>(&schema.ir, ty).map_err(|e| e.to_string())?;
        let bytes = if layout.fixed {
            let end = offset.checked_add(layout.size).ok_or(outside)?;
            self.heap.get(offset..end).ok_or(outside)?
        } else {
            let count = self.heap.get(offset..offset + 2).ok_or(outside)?;
            let start = offset + 2;
            self.heap.get(start..start + usize::from(u16::from_le_bytes([count[0], count[1]]))).ok_or(outside)?
        };
        // One budget for the argument values of the query.
        let decoded = pssz_to_json_within::<IJson>(&schema.ir, ty, bytes, self.handlers, &self.limits);
        let (json, has_unknown) = decoded.map_err(|e| format!("an argument value that is not valid: {e}"))?;
        if has_unknown {
            // Fields the schema does not know cannot be written as text.
            return Err("an argument value with fields its type does not have".into());
        }
        graphql_value(schema, ty, &json, &mut self.out)
    }
}

/// The GraphQL text of a compiled query.
///
/// Compiling the result with [`Query::new`] against the same `schema` (and
/// `handlers`, and no variables) gives the same `pql`, byte for byte, and
/// the same `keys`, for any `query` the compiler produced. A response key is
/// written as an alias only where it differs from the field's name; a
/// mutation starts with `mutation`; what is selected on a union is written
/// as `... on Member { ... }` for each member; an argument value in the heap
/// is decoded with the schema and written as a literal.
///
/// Fragments, directives and the variables that were given a value when
/// the query was compiled are not recovered: the compiler resolved them,
/// and pql does not hold them. The parameters of a prepared query are
/// written as its variables again — `query($id: Int!, $first: Int = 25)`,
/// each with the type of the argument it is given to and its default —
/// and preparing that text ([`Query::prepare`]) gives the same pql. Their
/// names are `query.parameters`'; `$p0`, `$p1`, … when that is empty.
///
/// `query.pql` and `query.keys` need not come from the compiler: anything
/// that is not a well-formed query against `schema` is an `Err`.
pub fn to_graphql(schema: &GqlSchema, query: &Query, handlers: Option<&CustomHandlers>) -> Result<String, String> {
    let pql = query.pql.as_slice();
    if pql.len() < 8 || pql[0] != b'p' || pql[1] != 1 {
        return Err("not a pql query".into());
    }
    let parameter_count = usize::from(pql[3]);
    let unit_count = usize::from(u16::from_le_bytes([pql[4], pql[5]]));
    let heap_bytes = usize::from(u16::from_le_bytes([pql[6], pql[7]]));
    let units_end = 8 + 2 * unit_count;
    let heap_at = units_end + 4 * parameter_count;
    if pql.len() != heap_at + heap_bytes {
        return Err("the size does not match the header".into());
    }
    let (root, prefix) = match (pql[2], schema.mutation, parameter_count) {
        (0, _, 0) => (schema.query, ""),
        (0, _, _) => (schema.query, "query"),
        (1, Some(mutation), 0) => (mutation, "mutation "),
        (1, Some(mutation), _) => (mutation, "mutation"),
        (1, None, _) => return Err("a mutation for a schema that has none".into()),
        _ => return Err("not a pql query".into()),
    };
    if !query.parameters.is_empty() && query.parameters.len() != parameter_count {
        return Err("the parameter names are not one per parameter".into());
    }
    let mut writer = Writer {
        schema,
        units: &pql[8..units_end],
        heap: &pql[heap_at..],
        keys: &query.keys,
        key: 0,
        handlers,
        out: String::new(),
        parameters: &pql[units_end..heap_at],
        used: vec![None; parameter_count],
        names: &query.parameters,
        limits: crate::pssz::dynamic::ReadLimits::default(),
    };
    writer.set(root, 0, unit_count, 0)?;
    if writer.key != query.keys.len() {
        return Err("more keys than fields".into());
    }
    let definitions = if parameter_count == 0 { String::new() } else { writer.definitions()? };
    Ok(format!("{prefix}{definitions}{}", writer.out))
}
