//! The client side: query text to pql, and the PSSZ response to JSON.
//!
//! ```ignore
//! let schema: GqlSchema = ...;                       // the service's, from its bytes
//! let query = Query::new(&schema, text, None, &variables, handlers)?;
//! let response = send(&query.pql);                   // PSSZ
//! let json = query.reader(&schema, handlers)?.to_json(&response)?;
//! ```
//!
//! Everything that needs names happens here, once per query: fields are
//! resolved to slots, aliases become the response keys the client keeps,
//! fragments are expanded, `@skip` / `@include` are decided, variables are
//! substituted, and each argument value becomes the PSSZ of its type. What is
//! sent is the selection as slots and the argument values.
//!
//! Not here: interfaces, subscriptions, and introspection (`__schema`,
//! `__type`; see `introspection.rs` for answering those from the schema).

use super::exec::{
    fold, member_signature, FieldError, ARGS, INDEX, ON, PARAMETER, PARAM_DEFAULT, PARAM_REQUIRED, SET, SIGNATURE_START,
    TYPENAME, TYPENAME_SIGNATURE,
};
use super::parser::{self, Directive, Document, Field as AstField, Operation, OperationKind, Pos, Selection, TypeExpr, Value};
use super::prepared::Values;
use super::schema::{Arg, FieldType, GqlSchema, ObjectType};
use crate::pssz::dynamic::json::{json_to_pssz, json_to_pssz_with, CustomHandlers};
use crate::pssz::dynamic::transcode::JsonTranscoder;
use crate::pssz::{Pssz, PsszResult};
use crate::pssz_schema_ir::{AnyType, AnyValue, Attribute, List, Member, Object, Optional, Variant};
use crate::IJson;
use std::collections::HashMap;

const MAX_DEPTH: usize = 32;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CompileError {
    pub message: String,
    pub pos: Pos,
}

impl std::fmt::Display for CompileError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{} (line {}, column {})", self.message, self.pos.line, self.pos.column)
    }
}

fn error<T>(pos: Pos, message: impl Into<String>) -> Result<T, CompileError> {
    Err(CompileError { message: message.into(), pos })
}

/// Variable values, by name.
pub type Variables = HashMap<String, Value>;

/// The `variables` object of a GraphQL request, from its JSON text.
pub fn variables_from_json(text: &str) -> Result<Variables, String> {
    fn value(v: &serde_json::Value) -> Value {
        match v {
            serde_json::Value::Null => Value::Null,
            serde_json::Value::Bool(b) => Value::Boolean(*b),
            serde_json::Value::Number(n) if n.is_f64() => Value::Float(n.to_string()),
            serde_json::Value::Number(n) => Value::Int(n.to_string()),
            serde_json::Value::String(s) => Value::String(s.clone()),
            serde_json::Value::Array(a) => Value::List(a.iter().map(value).collect()),
            serde_json::Value::Object(o) => Value::Object(o.iter().map(|(k, v)| (k.clone(), value(v))).collect()),
        }
    }
    match serde_json::from_str::<serde_json::Value>(text).map_err(|e| e.to_string())? {
        serde_json::Value::Object(o) => Ok(o.iter().map(|(k, v)| (k.clone(), value(v))).collect()),
        serde_json::Value::Null => Ok(Variables::new()),
        _ => Err("variables must be a JSON object".into()),
    }
}

/// One field of a selection set after fragments are expanded and fields with
/// one response key are merged.
struct Collected<'a> {
    key: &'a str,
    field: &'a AstField,
    sets: Vec<&'a [Selection]>,
}

struct Compiler<'a> {
    schema: &'a GqlSchema,
    doc: &'a Document,
    operation: &'a Operation,
    variables: &'a Variables,
    handlers: Option<&'a CustomHandlers>,
    units: Vec<u16>,
    heap: Vec<u8>,
    keys: Vec<String>,
    field_units: Vec<u32>,
    positions: Vec<Pos>,
    signature: u64,
    /// Selections visited so far: fragments that spread fragments can make
    /// a short text expand without bound.
    visited: std::cell::Cell<u32>,
    /// Preparing: a variable `variables` has no value for is a parameter,
    /// and its value is each request's.
    prepare: bool,
    /// Preparing: per variable definition, what its uses as a parameter
    /// have said of it so far.
    uses: Vec<Option<Use<'a>>>,
    /// Preparing: the argument units that name a parameter, and the
    /// definition each names (numbered once it is known which are used).
    parameter_units: Vec<(usize, usize)>,
}

/// A parameter, from its first use.
struct Use<'a> {
    arg: &'a Arg,
    /// The heap offset of its default.
    default: Option<u16>,
    /// Every argument it is given to may be null.
    optional: bool,
}

/// What an argument is given.
enum Given<'a> {
    Null,
    Value(&'a Value),
    /// The variable definition whose value each request gives.
    Parameter(usize),
}

/// A variable's declared type as text: `[String!]!`.
fn type_text(ty: &TypeExpr, out: &mut String) {
    match ty {
        TypeExpr::Named(name) => out.push_str(name),
        TypeExpr::List(inner) => {
            out.push('[');
            type_text(inner, out);
            out.push(']');
        }
        TypeExpr::NonNull(inner) => {
            type_text(inner, out);
            out.push('!');
        }
    }
}

/// A value as JSON text. A variable has no place in it.
fn value_json(value: &Value, depth: usize, out: &mut String) -> Result<(), &'static str> {
    if depth > MAX_DEPTH {
        return Err("The value is nested too deeply.");
    }
    match value {
        Value::Variable(_) => return Err("A variable's value cannot hold a variable."),
        Value::Int(text) if wide_integer(text) => json_string(text, out),
        Value::Int(text) | Value::Float(text) => out.push_str(text),
        Value::String(text) | Value::Enum(text) => json_string(text, out),
        Value::Boolean(b) => out.push_str(if *b { "true" } else { "false" }),
        Value::Null => out.push_str("null"),
        Value::List(items) => {
            out.push('[');
            for (i, item) in items.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                value_json(item, depth + 1, out)?;
            }
            out.push(']');
        }
        Value::Object(members) => {
            out.push('{');
            for (i, (name, item)) in members.iter().enumerate() {
                if i > 0 {
                    out.push(',');
                }
                json_string(name, out);
                out.push(':');
                value_json(item, depth + 1, out)?;
            }
            out.push('}');
        }
    }
    Ok(())
}

/// I-JSON writes an integer beyond 2^53 - 1 as a string; GraphQL has it as
/// a plain integer literal.
fn wide_integer(text: &str) -> bool {
    text.trim_start_matches('-').len() > 15 && text.parse::<i128>().map_or(true, |v| v.unsigned_abs() > (1u128 << 53) - 1)
}

/// The most selections a query may have once its fragments are expanded.
const MAX_SELECTIONS: u32 = 1_000_000;

#[derive(Clone, Copy)]
enum Composite {
    Object(u32),
    Union(u32),
}

fn composite_of(ty: &FieldType) -> Option<Composite> {
    match ty {
        FieldType::Leaf { .. } => None,
        FieldType::Object(index) => Some(Composite::Object(*index)),
        FieldType::Union(index) => Some(Composite::Union(*index)),
        FieldType::Option(inner) | FieldType::List(inner) => composite_of(inner),
    }
}

fn json_string(text: &str, out: &mut String) {
    out.push('"');
    for c in text.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
}

/// The name of a member that an input object in `value` has and its type
/// does not, if there is one. The JSON a value is encoded from is read as
/// any JSON record is — unknown names are skipped — and a request must not
/// carry what the service would not be told of, so the compiler looks
/// first. `variable` gives the value of a variable inside `value`. A value
/// that is not of the type's shape is the encoder's to refuse.
fn unknown_member<'v>(
    schema: &GqlSchema,
    ty: &AnyType,
    value: &'v Value,
    variable: &dyn Fn(&str) -> Option<&'v Value>,
    depth: usize,
) -> Option<&'v str> {
    if depth > 2 * MAX_DEPTH {
        return None;
    }
    let value = match value {
        Value::Variable(name) => variable(name)?,
        other => other,
    };
    let ty = schema.ir.resolve(ty).ok()?;
    let next = |ty: &AnyType, value: &'v Value| unknown_member(schema, ty, value, variable, depth + 1);
    match (&ty.value, value) {
        (AnyValue::Option(inner), value) => next(&inner.r#type, value),
        (AnyValue::Custom(custom), value) if custom.id == "box" => next(&custom.r#type, value),
        (AnyValue::Struct(crate::pssz_schema_ir::Struct { members, .. }) | AnyValue::Object(Object { members, .. }), Value::Object(given)) => {
            given.iter().find_map(|(name, value)| match members.iter().find(|member| member.name == *name) {
                Some(member) => next(&member.r#type, value),
                None => Some(name.as_str()),
            })
        }
        (AnyValue::List(List { r#type }), Value::List(items)) => items.iter().find_map(|item| next(r#type, item)),
        (AnyValue::BoundedList(list), Value::List(items)) => items.iter().find_map(|item| next(&list.r#type, item)),
        (AnyValue::Array(array), Value::List(items)) => items.iter().find_map(|item| next(&array.r#type, item)),
        (AnyValue::Tuple(tuple), Value::List(items)) => {
            tuple.members.iter().zip(items).find_map(|(member, item)| next(member, item))
        }
        _ => None,
    }
}

/// What a client is told when a request is asked for of a query with
/// parameters and no values: every client says it in these words.
pub const NEEDS_VALUES: &str = "the query has parameters: a request needs their values";

impl<'a> Compiler<'a> {
    /// A variable's value: what the request gives, else the definition's
    /// default. `Ok(None)`: defined, with neither.
    fn variable(&self, name: &str, pos: Pos) -> Result<Option<&'a Value>, CompileError> {
        let Some(definition) = self.operation.variables.iter().find(|v| v.name == name) else {
            return error(pos, format!("Variable \"${name}\" is not defined."));
        };
        Ok(self.variables.get(name).or(definition.default.as_ref()))
    }

    /// Preparing: the definition of the variable `name` when it is a
    /// parameter (it is defined, and was given no value to compile in).
    fn parameter(&self, name: &str) -> Option<usize> {
        if !self.prepare || self.variables.contains_key(name) {
            return None;
        }
        self.operation.variables.iter().position(|v| v.name == name)
    }

    /// A variable given to an argument as its whole value: its declared
    /// type must be the argument's (the outer `!` aside), and one that may
    /// be null needs a default to feed a required argument. This is asked
    /// whether the variable's value is compiled in or is each request's, so
    /// a text is refused the same way whichever is done with it. Returns
    /// the default, when it is one that counts.
    fn declared(&self, definition: usize, arg: &Arg, field: &AstField) -> Result<Option<&'a Value>, CompileError> {
        let operation: &'a Operation = self.operation;
        let variable = &operation.variables[definition];
        let (declared, required) = match &variable.ty {
            TypeExpr::NonNull(inner) => (&**inner, true),
            other => (other, false),
        };
        let mut text = String::new();
        type_text(declared, &mut text);
        if text != arg.type_name.replace(' ', "") {
            return error(
                field.pos,
                format!(
                    "Variable \"${}\" is declared \"{text}\" and argument \"{}\" of field \"{}\" takes \"{}\".",
                    variable.name, arg.name, field.name, arg.type_name
                ),
            );
        }
        let default = variable.default.as_ref().filter(|value| **value != Value::Null);
        if !arg.optional && !required && default.is_none() {
            return error(
                field.pos,
                format!(
                    "Variable \"${}\" may be null and argument \"{}\" of field \"{}\" is required: declare it \"{text}!\" or give it a default.",
                    variable.name, arg.name, field.name
                ),
            );
        }
        Ok(default)
    }

    /// The use of parameter `definition` as the argument `arg`: its unit
    /// (the parameter is numbered when the query is whole). Its first use
    /// says what type it has and puts its default in the heap; every other
    /// use must be at that type.
    fn parameter_unit(&mut self, definition: usize, arg: &'a Arg, field: &'a AstField) -> Result<(), CompileError> {
        let operation: &'a Operation = self.operation;
        let variable = &operation.variables[definition];
        let default = self.declared(definition, arg, field)?;
        match &mut self.uses[definition] {
            Some(first) if first.arg.ty != arg.ty => {
                return error(
                    field.pos,
                    format!(
                        "Variable \"${}\" is given to arguments of different types (\"{}\" and \"{}\"): a parameter has one.",
                        variable.name, first.arg.name, arg.name
                    ),
                )
            }
            Some(first) => first.optional &= arg.optional,
            None => {
                let default = match default {
                    Some(value) => Some(self.heap_value(arg, value, field)?),
                    None => None,
                };
                self.uses[definition] = Some(Use { arg, default, optional: arg.optional });
            }
        }
        self.parameter_units.push((self.units.len(), definition));
        Ok(())
    }

    /// Puts `value`, the PSSZ of the type of `arg`, in the heap: as it is
    /// when the type has a fixed size, else after its byte count.
    fn heap_value(&mut self, arg: &Arg, value: &'a Value, field: &AstField) -> Result<u16, CompileError> {
        let schema = self.schema;
        let mut text = String::new();
        self.json(value, field.pos, 0, &mut text)?;
        let variable = |name: &str| self.variables.get(name).or_else(|| {
            self.operation.variables.iter().find(|v| v.name == name).and_then(|v| v.default.as_ref())
        });
        if let Some(name) = unknown_member(schema, &arg.ty, value, &variable, 0) {
            return error(
                field.pos,
                format!(
                    "Argument \"{}\" of field \"{}\" has a member \"{name}\" that its type does not have.",
                    arg.name, field.name
                ),
            );
        }
        let encoded = match self.handlers {
            Some(handlers) => json_to_pssz_with::<IJson>(&schema.ir, &arg.ty, text.as_bytes(), handlers),
            None => json_to_pssz::<IJson>(&schema.ir, &arg.ty, text.as_bytes()),
        };
        let Ok(encoded) = encoded else {
            return error(
                field.pos,
                format!("Argument \"{}\" of field \"{}\" has an invalid value: {text}", arg.name, field.name),
            );
        };
        let layout = crate::pssz::dynamic::layout::<Pssz>(&schema.ir, &arg.ty)
            .map_err(|e| CompileError { message: e.to_string(), pos: field.pos })?;
        let at = self.heap.len();
        if !layout.fixed {
            let Ok(count) = u16::try_from(encoded.len()) else {
                return error(field.pos, format!("Argument \"{}\" is too large.", arg.name));
            };
            self.heap.extend_from_slice(&count.to_le_bytes());
        }
        self.heap.extend_from_slice(&encoded);
        let (Ok(at), true) = (u16::try_from(at), self.heap.len() <= usize::from(u16::MAX)) else {
            return error(field.pos, "The query's arguments are too large.");
        };
        Ok(at)
    }

    /// `value` as JSON text, variables substituted.
    fn json(&self, value: &'a Value, pos: Pos, depth: usize, out: &mut String) -> Result<(), CompileError> {
        if depth > MAX_DEPTH {
            return error(pos, "The value is nested too deeply.");
        }
        match value {
            Value::Variable(name) if self.parameter(name).is_some() => {
                return error(
                    pos,
                    format!(
                        "Variable \"${name}\" is inside a list or an input object: a parameter is a whole argument value. Give it a value when the query is prepared, or pass the whole argument as one variable."
                    ),
                )
            }
            Value::Variable(name) => match self.variable(name, pos)? {
                Some(inner) => self.json(inner, pos, depth + 1, out)?,
                None => out.push_str("null"),
            },
            Value::Int(text) if wide_integer(text) => json_string(text, out),
            Value::Int(text) | Value::Float(text) => out.push_str(text),
            Value::String(text) | Value::Enum(text) => json_string(text, out),
            Value::Boolean(b) => out.push_str(if *b { "true" } else { "false" }),
            Value::Null => out.push_str("null"),
            Value::List(items) => {
                out.push('[');
                for (i, item) in items.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    self.json(item, pos, depth + 1, out)?;
                }
                out.push(']');
            }
            Value::Object(members) => {
                out.push('{');
                for (i, (name, item)) in members.iter().enumerate() {
                    if i > 0 {
                        out.push(',');
                    }
                    json_string(name, out);
                    out.push(':');
                    self.json(item, pos, depth + 1, out)?;
                }
                out.push('}');
            }
        }
        Ok(())
    }

    fn visit(&self) -> Result<(), CompileError> {
        self.visited.set(self.visited.get() + 1);
        if self.visited.get() > MAX_SELECTIONS {
            return error(self.operation.pos, "The query is too large.");
        }
        Ok(())
    }

    /// Whether `@skip` / `@include` keep a selection.
    fn included(&self, directives: &'a [Directive]) -> Result<bool, CompileError> {
        for directive in directives {
            let skip = match directive.name.as_str() {
                "skip" => true,
                "include" => false,
                other => return error(directive.pos, format!("Unknown directive \"@{other}\".")),
            };
            let Some((_, condition)) = directive.arguments.iter().find(|(name, _)| name == "if") else {
                return error(directive.pos, format!("Directive \"@{}\" needs the argument \"if\".", directive.name));
            };
            let condition = match condition {
                Value::Variable(name) if self.parameter(name).is_some() => {
                    return error(
                        directive.pos,
                        format!(
                            "Variable \"${name}\" decides what is selected, and so the type of the answer: it cannot be a parameter. Give it a value when the query is prepared."
                        ),
                    )
                }
                Value::Variable(name) => self.variable(name, directive.pos)?,
                other => Some(other),
            };
            let Some(Value::Boolean(condition)) = condition else {
                return error(directive.pos, format!("Directive \"@{}\" needs a Boolean \"if\".", directive.name));
            };
            if *condition == skip {
                return Ok(false);
            }
        }
        Ok(true)
    }

    fn collect(
        &self,
        object: &ObjectType,
        selections: &'a [Selection],
        spreading: &mut Vec<&'a str>,
        out: &mut Vec<Collected<'a>>,
    ) -> Result<(), CompileError> {
        for selection in selections {
            self.visit()?;
            match selection {
                Selection::Field(field) => {
                    if !self.included(&field.directives)? {
                        continue;
                    }
                    let key = field.alias.as_deref().unwrap_or(&field.name);
                    match out.iter_mut().find(|c| c.key == key) {
                        Some(existing) => {
                            if existing.field.name != field.name || existing.field.arguments != field.arguments {
                                return error(
                                    field.pos,
                                    format!("Fields \"{key}\" conflict: they select different fields or arguments."),
                                );
                            }
                            existing.sets.push(&field.selection);
                        }
                        None => out.push(Collected { key, field, sets: vec![&field.selection] }),
                    }
                }
                Selection::FragmentSpread { name, directives, pos } => {
                    if !self.included(directives)? {
                        continue;
                    }
                    let Some(fragment) = self.doc.fragments.iter().find(|f| f.name == *name) else {
                        return error(*pos, format!("Unknown fragment \"{name}\"."));
                    };
                    if spreading.len() > MAX_DEPTH {
                        return error(*pos, "Fragments are nested too deeply.");
                    }
                    if spreading.contains(&name.as_str()) {
                        return error(*pos, format!("Fragment \"{name}\" spreads itself."));
                    }
                    if fragment.type_condition != object.name {
                        return error(
                            *pos,
                            format!(
                                "Fragment \"{name}\" is on \"{}\" and cannot be spread on \"{}\".",
                                fragment.type_condition, object.name
                            ),
                        );
                    }
                    if !self.included(&fragment.directives)? {
                        continue;
                    }
                    spreading.push(name);
                    self.collect(object, &fragment.selection, spreading, out)?;
                    spreading.pop();
                }
                Selection::InlineFragment { type_condition, directives, selection, pos } => {
                    if !self.included(directives)? {
                        continue;
                    }
                    if type_condition.as_ref().is_some_and(|on| *on != object.name) {
                        return error(
                            *pos,
                            format!(
                                "A fragment on \"{}\" cannot be spread on \"{}\".",
                                type_condition.as_deref().unwrap_or(""),
                                object.name
                            ),
                        );
                    }
                    self.collect(object, selection, spreading, out)?;
                }
            }
        }
        Ok(())
    }

    /// The selections on a union, sorted by the member they apply to:
    /// fragments on a member type, fragments on the union itself, and
    /// `__typename`, which applies to every member.
    fn union_members(
        &self,
        union_index: u32,
        selections: &'a [Selection],
        spreading: &mut Vec<&'a str>,
        out: &mut [Vec<&'a [Selection]>],
    ) -> Result<(), CompileError> {
        let schema = self.schema;
        let union = &schema.unions[union_index as usize];
        let member = |name: &str| union.members.iter().position(|m| schema.objects[*m as usize].name == name);
        for selection in selections {
            self.visit()?;
            let (condition, directives, inner, pos): (Option<&'a str>, &'a [Directive], &'a [Selection], Pos) =
                match selection {
                    Selection::Field(field) if field.name == "__typename" => {
                        if self.included(&field.directives)? {
                            for list in out.iter_mut() {
                                list.push(std::slice::from_ref(selection));
                            }
                        }
                        continue;
                    }
                    Selection::Field(field) => {
                        return error(
                            field.pos,
                            format!(
                                "Field \"{}\" cannot be selected on the union \"{}\": select it in a fragment on a member type.",
                                field.name, union.name
                            ),
                        )
                    }
                    Selection::FragmentSpread { name, directives, pos } => {
                        let Some(fragment) = self.doc.fragments.iter().find(|f| f.name == *name) else {
                            return error(*pos, format!("Unknown fragment \"{name}\"."));
                        };
                        if spreading.len() > MAX_DEPTH {
                        return error(*pos, "Fragments are nested too deeply.");
                    }
                    if spreading.contains(&name.as_str()) {
                            return error(*pos, format!("Fragment \"{name}\" spreads itself."));
                        }
                        if !self.included(directives)? || !self.included(&fragment.directives)? {
                            continue;
                        }
                        if fragment.type_condition == union.name {
                            spreading.push(name);
                            self.union_members(union_index, &fragment.selection, spreading, out)?;
                            spreading.pop();
                            continue;
                        }
                        (Some(&fragment.type_condition), &[], &fragment.selection, *pos)
                    }
                    Selection::InlineFragment { type_condition, directives, selection, pos } => {
                        (type_condition.as_deref(), directives, selection, *pos)
                    }
                };
            if !self.included(directives)? {
                continue;
            }
            match condition {
                None => self.union_members(union_index, inner, spreading, out)?,
                Some(name) if name == union.name => self.union_members(union_index, inner, spreading, out)?,
                Some(name) => match member(name) {
                    Some(index) => out[index].push(inner),
                    None => {
                        return error(pos, format!("\"{name}\" is not a member of the union \"{}\".", union.name))
                    }
                },
            }
        }
        Ok(())
    }

    fn union(&mut self, union_index: u32, sets: &[&'a [Selection]], pos: Pos, depth: usize) -> Result<(), CompileError> {
        if depth > MAX_DEPTH {
            return error(pos, "Selection sets are nested too deeply.");
        }
        let schema = self.schema;
        let union = &schema.unions[union_index as usize];
        let mut members: Vec<Vec<&'a [Selection]>> = vec![Vec::new(); union.members.len()];
        for selections in sets {
            self.union_members(union_index, selections, &mut Vec::new(), &mut members)?;
        }
        if members.iter().all(Vec::is_empty) {
            return error(pos, format!("Nothing is selected on \"{}\".", union.name));
        }
        for (index, lists) in members.iter().enumerate() {
            if lists.is_empty() {
                continue;
            }
            self.signature = fold(self.signature, member_signature(index));
            self.units.push(ON | index as u16);
            let length_at = self.units.len();
            self.units.push(0);
            self.set(union.members[index], lists, pos, depth)?;
            let Ok(length) = u16::try_from(self.units.len() - length_at - 1) else {
                return error(pos, "The query is too large.");
            };
            self.units[length_at] = length;
        }
        Ok(())
    }

    fn set(&mut self, object_index: u32, sets: &[&'a [Selection]], pos: Pos, depth: usize) -> Result<(), CompileError> {
        if depth > MAX_DEPTH {
            return error(pos, "Selection sets are nested too deeply.");
        }
        let schema = self.schema;
        let object = &schema.objects[object_index as usize];
        let mut collected = Vec::new();
        for selections in sets {
            self.collect(object, selections, &mut Vec::new(), &mut collected)?;
        }
        if collected.is_empty() {
            return error(pos, format!("Nothing is selected on \"{}\".", object.name));
        }
        for item in collected {
            let field = item.field;
            if field.name == "__typename" {
                if !field.arguments.is_empty() || item.sets.iter().any(|s| !s.is_empty()) {
                    return error(field.pos, "\"__typename\" takes no arguments and has no subfields.");
                }
                self.signature = fold(self.signature, TYPENAME_SIGNATURE);
                self.field_units.push(self.units.len() as u32);
                self.positions.push(field.pos);
                self.units.push(TYPENAME);
                self.keys.push(item.key.to_string());
                continue;
            }
            if field.name.starts_with("__") {
                return error(
                    field.pos,
                    format!("\"{}\" is answered from the schema, not by the service (see introspection).", field.name),
                );
            }
            let Some((slot, described)) = object.field(&field.name) else {
                return error(field.pos, format!("Cannot query field \"{}\" on type \"{}\".", field.name, object.name));
            };
            let child = composite_of(&described.ty);
            let selects = item.sets.iter().any(|s| !s.is_empty());
            match (child, selects) {
                (Some(_), false) => {
                    return error(field.pos, format!("Field \"{}\" needs a selection of subfields.", field.name))
                }
                (None, true) => {
                    return error(field.pos, format!("Field \"{}\" has no subfields to select.", field.name))
                }
                _ => (),
            }

            // The arguments that are given, by parameter index.
            let mut given: Vec<(usize, Given<'a>)> = Vec::new();
            for (name, value) in &field.arguments {
                let Some(index) = described.args.iter().position(|a| a.name == *name) else {
                    return error(field.pos, format!("Unknown argument \"{name}\" on field \"{}\".", field.name));
                };
                if given.iter().any(|(i, _)| *i == index) {
                    return error(field.pos, format!("Argument \"{name}\" is given twice."));
                }
                let value = match value {
                    Value::Variable(variable) => match self.parameter(variable) {
                        Some(definition) => {
                            given.push((index, Given::Parameter(definition)));
                            continue;
                        }
                        None => {
                            let value = self.variable(variable, field.pos)?;
                            // Its value is compiled in; its declaration is
                            // held to what a parameter's is.
                            if let Some(definition) = self.operation.variables.iter().position(|v| v.name == *variable) {
                                self.declared(definition, &described.args[index], field)?;
                            }
                            value
                        }
                    },
                    other => Some(other),
                };
                match value {
                    // A variable with no value: the argument is not given.
                    None => (),
                    Some(Value::Null) => given.push((index, Given::Null)),
                    Some(value) => given.push((index, Given::Value(value))),
                }
            }
            for (index, arg) in described.args.iter().enumerate() {
                let value = given.iter().find(|(i, _)| *i == index);
                // (Whether a parameter may feed a required argument is
                // asked where its unit is written.)
                if !arg.optional && !matches!(value, Some((_, Given::Value(_) | Given::Parameter(_)))) {
                    return error(
                        field.pos,
                        format!("Argument \"{}\" of field \"{}\" is required.", arg.name, field.name),
                    );
                }
            }
            given.sort_by_key(|(index, _)| *index);

            self.signature = fold(self.signature, described.signature);
            self.field_units.push(self.units.len() as u32);
            self.positions.push(field.pos);
            self.units.push(slot | if child.is_some() { SET } else { 0 } | if given.is_empty() { 0 } else { ARGS });
            self.keys.push(item.key.to_string());
            let length_at = self.units.len();
            if child.is_some() {
                self.units.push(0);
            }
            for (n, (index, value)) in given.iter().enumerate() {
                let head = if n + 1 == given.len() { 0x8000 } else { 0 } | (*index as u16) << 10;
                let arg = &described.args[*index];
                let value = match value {
                    Given::Null => {
                        self.units.push(head | 2 << 8);
                        continue;
                    }
                    Given::Parameter(definition) => {
                        self.parameter_unit(*definition, arg, field)?;
                        self.units.push(head | PARAMETER << 8);
                        continue;
                    }
                    Given::Value(value) => *value,
                };
                // A small non-negative integer for an integer type: in the unit.
                let wire = schema.ir.wire(&arg.ty).map_err(|e| CompileError { message: e.to_string(), pos: field.pos })?;
                if let (AnyValue::Int(int), Value::Int(text)) = (&wire.value, value) {
                    // 128..=255 is no value of a signed 8-bit type.
                    let most = if int.bits == 8 && int.isSigned { 127 } else { 255 };
                    if let (true, Ok(small)) = (int.bits >= 8 && int.bits <= 64, text.parse::<u8>()) {
                        if small <= most {
                            self.units.push(head | u16::from(small));
                            continue;
                        }
                    }
                }
                let at = self.heap_value(arg, value, field)?;
                self.units.push(head | 1 << 8);
                self.units.push(at);
            }
            if let Some(child) = child {
                let start = self.units.len();
                match child {
                    Composite::Object(object) => self.set(object, &item.sets, field.pos, depth + 1)?,
                    Composite::Union(union) => self.union(union, &item.sets, field.pos, depth + 1)?,
                }
                let Ok(length) = u16::try_from(self.units.len() - start) else {
                    return error(field.pos, "The query is too large.");
                };
                self.units[length_at] = length;
            }
        }
        Ok(())
    }
}

/// A query ready to send, and what is needed to read its response.
#[derive(Clone, Debug, PartialEq)]
pub struct Query {
    /// The bytes a service executes.
    pub pql: Vec<u8>,
    /// The response key of each field unit, in order.
    pub keys: Vec<String>,
    /// The unit index of each field, in the same order.
    pub units: Vec<u32>,
    /// Where each field is in the query text.
    pub positions: Vec<Pos>,
    /// The type of the response.
    pub response: AnyType,
    /// What the query expects of the fields it uses (`exec::fold`): a
    /// service whose fields differ does not run it.
    pub signature: u64,
    /// The parameters of a prepared query ([`Query::prepare`]), in the
    /// order a request gives their values. Empty for a query whose
    /// arguments are all in it.
    pub parameters: Vec<Parameter>,
}

/// One parameter of a prepared query: a variable of its text whose value
/// each request gives.
#[derive(Clone, Debug, PartialEq)]
pub struct Parameter {
    /// The variable's name, without the `$`.
    pub name: String,
    /// The GraphQL type of the arguments it is given to, without the outer
    /// `!` (`Int`, `[String!]`).
    pub type_name: String,
    /// The wire type of its value.
    pub ty: AnyType,
    /// Declared non-null (`$id: Int!`): null is not a value of it, and a
    /// request must give it one unless it has a default.
    pub required: bool,
    /// Null is a value a request may give it: it was not declared non-null,
    /// and no argument it is given to is required.
    pub nullable: bool,
    /// The value used by a request that gives none. It is in the query.
    pub default: Option<Value>,
}

impl Query {
    /// Compiles `text` against `schema`. `operation` names the operation when
    /// the document has several.
    pub fn new(
        schema: &GqlSchema,
        text: &str,
        operation: Option<&str>,
        variables: &Variables,
        handlers: Option<&CustomHandlers>,
    ) -> Result<Self, CompileError> {
        let doc = parser::parse(text).map_err(|e| CompileError { message: e.message, pos: e.pos })?;
        Self::from_document(schema, &doc, operation, variables, handlers)
    }

    /// Compiles `text` once, for many requests: a variable that `bound` has
    /// no value for becomes a *parameter* ([`Query::parameters`]), and each
    /// request gives its value ([`Query::request`]) without compiling
    /// anything. `bound` is for the variables that cannot be parameters
    /// (those `@skip` / `@include` test, those inside a list or an input
    /// object) and is usually empty.
    ///
    /// A parameter is a whole argument value. Its type is that of the
    /// argument it is given to, which its declaration must name; given to
    /// several, they must have one wire type. A default is compiled into
    /// the query. A variable no argument uses is not a parameter.
    pub fn prepare(
        schema: &GqlSchema,
        text: &str,
        operation: Option<&str>,
        bound: &Variables,
        handlers: Option<&CustomHandlers>,
    ) -> Result<Self, CompileError> {
        let doc = parser::parse(text).map_err(|e| CompileError { message: e.message, pos: e.pos })?;
        Self::compile(schema, &doc, operation, bound, handlers, true)
    }

    /// [`Query::new`] for a document that is already parsed.
    pub fn from_document(
        schema: &GqlSchema,
        doc: &Document,
        operation: Option<&str>,
        variables: &Variables,
        handlers: Option<&CustomHandlers>,
    ) -> Result<Self, CompileError> {
        Self::compile(schema, doc, operation, variables, handlers, false)
    }

    fn compile(
        schema: &GqlSchema,
        doc: &Document,
        operation: Option<&str>,
        variables: &Variables,
        handlers: Option<&CustomHandlers>,
        prepare: bool,
    ) -> Result<Self, CompileError> {
        let selected = match operation {
            Some(name) => doc.operations.iter().find(|o| o.name.as_deref() == Some(name)),
            None if doc.operations.len() == 1 => doc.operations.first(),
            None => None,
        };
        let Some(selected) = selected else {
            return error(Pos { line: 1, column: 1 }, "The document has no operation to run, or several and no name.");
        };
        let (root, op) = match (selected.kind, schema.mutation) {
            (OperationKind::Query, _) => (schema.query, 0u8),
            (OperationKind::Mutation, Some(mutation)) => (mutation, 1u8),
            (OperationKind::Mutation, None) => return error(selected.pos, "This service has no mutations."),
            (OperationKind::Subscription, _) => return error(selected.pos, "Subscriptions are not supported."),
        };
        for variable in &selected.variables {
            if !prepare
                && !variables.contains_key(&variable.name)
                && variable.default.is_none()
                && matches!(variable.ty, parser::TypeExpr::NonNull(_))
            {
                return error(variable.pos, format!("Variable \"${}\" is required.", variable.name));
            }
        }
        let mut compiler = Compiler {
            schema,
            doc,
            operation: selected,
            variables,
            handlers,
            units: Vec::new(),
            heap: Vec::new(),
            keys: Vec::new(),
            field_units: Vec::new(),
            positions: Vec::new(),
            signature: SIGNATURE_START,
            visited: std::cell::Cell::new(0),
            prepare,
            uses: selected.variables.iter().map(|_| None).collect(),
            parameter_units: Vec::new(),
        };
        compiler.set(root, &[&selected.selection], selected.pos, 0)?;
        let Ok(unit_count) = u16::try_from(compiler.units.len()) else {
            return error(selected.pos, "The query is too large.");
        };
        // The parameters: the variables an argument uses, in the order they
        // are defined. Each use is numbered now that this is known.
        let mut parameters = Vec::new();
        let mut table: Vec<u16> = Vec::new();
        let mut numbers: Vec<u16> = vec![0; selected.variables.len()];
        for (definition, (variable, used)) in selected.variables.iter().zip(&compiler.uses).enumerate() {
            let Some(used) = used else { continue };
            numbers[definition] = parameters.len() as u16;
            let required = matches!(variable.ty, TypeExpr::NonNull(_));
            table.push(if required { PARAM_REQUIRED } else { 0 } | if used.default.is_some() { PARAM_DEFAULT } else { 0 });
            table.push(used.default.unwrap_or(0));
            parameters.push(Parameter {
                name: variable.name.clone(),
                type_name: used.arg.type_name.clone(),
                ty: used.arg.ty.clone(),
                required,
                nullable: !required && used.optional,
                default: variable.default.clone().filter(|value| *value != Value::Null),
            });
        }
        let Ok(parameter_count) = u8::try_from(parameters.len()) else {
            return error(selected.pos, "The query has more parameters than a query can have (255).");
        };
        for (unit, definition) in &compiler.parameter_units {
            compiler.units[*unit] |= numbers[*definition];
        }
        let mut pql = vec![b'p', 1, op, parameter_count];
        pql.extend_from_slice(&unit_count.to_le_bytes());
        pql.extend_from_slice(&(compiler.heap.len() as u16).to_le_bytes());
        for unit in compiler.units.iter().chain(&table) {
            pql.extend_from_slice(&unit.to_le_bytes());
        }
        pql.extend_from_slice(&compiler.heap);
        let keys = compiler.keys;
        let response = derive_response(schema, &pql, &keys)
            .map_err(|message| CompileError { message: message.into(), pos: selected.pos })?;
        Ok(Self {
            pql,
            keys,
            units: compiler.field_units,
            positions: compiler.positions,
            response,
            signature: compiler.signature,
            parameters,
        })
    }

    /// The parameter values of one request, as the bytes that follow the
    /// query in it: for each parameter of [`Query::parameters`] the value
    /// `values` has for its name, encoded as the PSSZ of its type. A name
    /// that is not there is a parameter not given (its default is used, or
    /// the argument is left out); `null` is null. `values` may hold other
    /// names: they are not sent.
    pub fn values(
        &self,
        schema: &GqlSchema,
        values: &Variables,
        handlers: Option<&CustomHandlers>,
    ) -> Result<Vec<u8>, String> {
        let mut out = Values::new(self.parameters.len());
        for parameter in &self.parameters {
            match values.get(&parameter.name) {
                None if parameter.required && parameter.default.is_none() => {
                    return Err(format!("Variable \"${}\" is required.", parameter.name))
                }
                None => out.nothing(),
                Some(Value::Null) if !parameter.nullable => {
                    return Err(format!("Variable \"${}\" cannot be null.", parameter.name))
                }
                Some(Value::Null) => out.null(),
                Some(value) => {
                    let mut text = String::new();
                    value_json(value, 0, &mut text).map_err(String::from)?;
                    if let Some(name) = unknown_member(schema, &parameter.ty, value, &|_| None, 0) {
                        return Err(format!(
                            "Variable \"${}\" has a member \"{name}\" that its type does not have.",
                            parameter.name
                        ));
                    }
                    let encoded = match handlers {
                        Some(handlers) => json_to_pssz_with::<IJson>(&schema.ir, &parameter.ty, text.as_bytes(), handlers),
                        None => json_to_pssz::<IJson>(&schema.ir, &parameter.ty, text.as_bytes()),
                    };
                    let Ok(encoded) = encoded else {
                        return Err(format!("Variable \"${}\" has an invalid value: {text}", parameter.name));
                    };
                    let layout = crate::pssz::dynamic::layout::<Pssz>(&schema.ir, &parameter.ty).map_err(|e| e.to_string())?;
                    if layout.fixed {
                        out.fixed(&encoded);
                    } else {
                        out.variable(&encoded);
                    }
                }
            }
        }
        out.finish().map_err(String::from)
    }

    /// The request body for one call of a prepared query: its signature,
    /// the query, and the parameter values ([`Query::values`]). Nothing is
    /// parsed or compiled.
    pub fn request(
        &self,
        schema: &GqlSchema,
        values: &Variables,
        handlers: Option<&CustomHandlers>,
    ) -> Result<Vec<u8>, String> {
        if self.parameters.is_empty() {
            return super::service::request(self);
        }
        let values = self.values(schema, values, handlers)?;
        Ok(super::prepared::request(self.signature, &self.pql, &values))
    }

    /// A reader of this query's response data: PSSZ to I-JSON text (a
    /// 64-bit integer beyond 2^53 - 1 is a string, as C++ `psio::graphql`
    /// writes it).
    pub fn reader<'a>(
        &'a self,
        schema: &'a GqlSchema,
        handlers: Option<&'a CustomHandlers>,
    ) -> PsszResult<JsonTranscoder<'a>> {
        JsonTranscoder::new::<IJson>(&schema.ir, &self.response, handlers)
    }

    /// [`Query::reader`] writing plain JSON: every 64-bit integer a number,
    /// as async-graphql writes them.
    pub fn plain_reader<'a>(
        &'a self,
        schema: &'a GqlSchema,
        handlers: Option<&'a CustomHandlers>,
    ) -> PsszResult<JsonTranscoder<'a>> {
        JsonTranscoder::new::<crate::Json>(&schema.ir, &self.response, handlers)
    }

    /// The GraphQL response for what a service answered
    /// ([`respond`](super::exec::respond)): `{"data":...}`, with
    /// `"errors":[{"message","locations","path"}]` when fields failed, or
    /// `{"errors":[{"message"}]}` when the query was refused.
    pub fn response_json(
        &self,
        schema: &GqlSchema,
        handlers: Option<&CustomHandlers>,
        answer: &[u8],
    ) -> Result<String, String> {
        self.response_json_as(schema, handlers, answer, false)
    }

    /// [`Query::response_json`], with the choice of how integers are
    /// written: `plain` is [`Query::plain_reader`]'s text.
    pub fn response_json_as(
        &self,
        schema: &GqlSchema,
        handlers: Option<&CustomHandlers>,
        answer: &[u8],
        plain: bool,
    ) -> Result<String, String> {
        // An answer and the schema it is read with come from a service the
        // caller does not control: the default limits are on.
        self.response_json_within(schema, handlers, answer, plain, &crate::pssz::dynamic::ReadLimits::default())
    }

    /// [`Query::response_json_as`], reading the answer under `limits`
    /// ([`ReadLimits`](crate::pssz::dynamic::ReadLimits), counted down
    /// here; `ReadLimits::none()` for a service that is the caller's own).
    /// An answer refused under them is an error whose text contains
    /// [`READ_LIMIT`](crate::pssz::dynamic::READ_LIMIT).
    pub fn response_json_within(
        &self,
        schema: &GqlSchema,
        handlers: Option<&CustomHandlers>,
        answer: &[u8],
        plain: bool,
        limits: &crate::pssz::dynamic::ReadLimits,
    ) -> Result<String, String> {
        let malformed = || String::from("the answer is not a pql response");
        match answer.first() {
            Some(1) => {
                let why = std::str::from_utf8(&answer[1..]).map_err(|_| malformed())?;
                Ok(request_error(why))
            }
            Some(0) => {
                let length = answer.get(1..5).ok_or_else(malformed)?;
                let length = u32::from_le_bytes([length[0], length[1], length[2], length[3]]) as usize;
                let data = answer.get(5..5 + length).ok_or_else(malformed)?;
                let errors = crate::pssz::decode_strict::<Pssz, Vec<FieldError>>(&answer[5 + length..])
                    .map_err(|_| malformed())?;
                let mut out = b"{\"data\":".to_vec();
                if data.is_empty() {
                    // No data bytes: a field that cannot be null failed with
                    // nothing nullable above it, and `data` is null. (A
                    // record is never empty: it has its header.)
                    out.extend_from_slice(b"null");
                } else {
                    let reader = if plain { self.plain_reader(schema, handlers) } else { self.reader(schema, handlers) };
                    reader
                        .map_err(|e| e.to_string())?
                        .transcode_within(data, &mut out, limits)
                        .map_err(|e| format!("{e:?}"))?;
                }
                let mut out = String::from_utf8(out).map_err(|_| malformed())?;
                if !errors.is_empty() {
                    out.push_str(",\"errors\":[");
                    for (i, error) in errors.iter().enumerate() {
                        if i > 0 {
                            out.push(',');
                        }
                        self.field_error(error, &mut out);
                    }
                    out.push(']');
                }
                out.push('}');
                Ok(out)
            }
            // Exactly that answer: one byte.
            Some(2) if answer.len() == 1 => Ok(request_error(super::exec::OTHER_DEFINITIONS.0)),
            _ => Err(malformed()),
        }
    }

    /// One field error as GraphQL writes it: the path in response keys, and
    /// where the failed field is in the query text.
    fn field_error(&self, error: &FieldError, out: &mut String) {
        out.push_str("{\"message\":");
        json_string(&error.message, out);
        let field = |unit: u32| self.units.iter().position(|u| *u == unit);
        if let Some(at) = error.path.iter().rev().find(|seg| **seg & INDEX == 0).and_then(|unit| field(*unit)) {
            let pos = self.positions[at];
            out.push_str(&format!(",\"locations\":[{{\"line\":{},\"column\":{}}}]", pos.line, pos.column));
        }
        out.push_str(",\"path\":[");
        for (i, seg) in error.path.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            if seg & INDEX != 0 {
                out.push_str(&(seg & !INDEX).to_string());
            } else {
                json_string(field(*seg).map(|at| self.keys[at].as_str()).unwrap_or("?"), out);
            }
        }
        out.push_str("]}");
    }
}

/// `{"errors":[{"message":...}]}`: a request that was not run.
pub fn request_error(message: &str) -> String {
    let mut out = String::from("{\"errors\":[{\"message\":");
    json_string(message, &mut out);
    out.push_str("}]}");
    out
}

/// The type of the response to `pql`: each selection set a record whose
/// members are `keys`, in order.
pub fn derive_response(schema: &GqlSchema, pql: &[u8], keys: &[String]) -> Result<AnyType, &'static str> {
    const MALFORMED: &str = "malformed pql";
    if pql.len() < 8 || pql[0] != b'p' || pql[1] != 1 || pql[2] > 1 {
        return Err(MALFORMED);
    }
    let count = usize::from(u16::from_le_bytes([pql[4], pql[5]]));
    let units = pql.get(8..8 + 2 * count).ok_or(MALFORMED)?;
    struct Walk<'a> {
        schema: &'a GqlSchema,
        units: &'a [u8],
        keys: &'a [String],
        key: usize,
    }
    impl Walk<'_> {
        fn unit(&self, at: usize) -> Result<u16, &'static str> {
            self.units.get(2 * at..2 * at + 2).map(|b| u16::from_le_bytes([b[0], b[1]])).ok_or(MALFORMED)
        }
        fn ty(&mut self, ty: &FieldType, begin: usize, end: usize, depth: usize) -> Result<AnyType, &'static str> {
            Ok(match ty {
                FieldType::Leaf { wire, .. } => wire.clone(),
                FieldType::Object(index) => self.set(*index, begin, end, depth + 1)?,
                FieldType::Union(index) => {
                    // One alternative per member type, written bare: the
                    // member under its own selection, or an empty record.
                    let schema = self.schema;
                    let union = schema.unions.get(*index as usize).ok_or(MALFORMED)?;
                    let mut members = Vec::new();
                    let mut at = begin;
                    for (member, object) in union.members.iter().enumerate() {
                        let selected = at < end && usize::from(self.unit(at)? & 0x0FFF) == member;
                        let ty = if selected {
                            if self.unit(at)? & 0xF000 != ON {
                                return Err(MALFORMED);
                            }
                            let length = usize::from(self.unit(at + 1)?);
                            at += 2 + length;
                            if at > end {
                                return Err(MALFORMED);
                            }
                            self.set(*object, at - length, at, depth + 1)?
                        } else {
                            AnyType::new(AnyValue::Object(Object { members: Vec::new(), attributes: Vec::new() }))
                        };
                        let name = schema.objects.get(*object as usize).ok_or(MALFORMED)?.name.clone();
                        members.push(Member { name, r#type: Box::new(ty), attributes: Vec::new() });
                    }
                    if at != end {
                        return Err(MALFORMED);
                    }
                    AnyType::new(AnyValue::Variant(Variant {
                        members,
                        attributes: vec![Attribute { name: "untagged".into(), value: None }],
                    }))
                }
                FieldType::Option(inner) => {
                    AnyType::new(AnyValue::Option(Optional { r#type: Box::new(self.ty(inner, begin, end, depth)?) }))
                }
                FieldType::List(inner) => {
                    AnyType::new(AnyValue::List(List { r#type: Box::new(self.ty(inner, begin, end, depth)?) }))
                }
            })
        }
        fn set(&mut self, object: u32, begin: usize, end: usize, depth: usize) -> Result<AnyType, &'static str> {
            if depth > MAX_DEPTH + 1 {
                return Err(MALFORMED);
            }
            let schema = self.schema;
            let object = schema.objects.get(object as usize).ok_or(MALFORMED)?;
            let mut members = Vec::new();
            let mut at = begin;
            while at < end {
                let unit = self.unit(at)?;
                at += 1;
                if unit & 0x0FFF == TYPENAME {
                    let name = self.keys.get(self.key).ok_or("fewer keys than fields")?.clone();
                    self.key += 1;
                    members.push(Member { name, r#type: Box::new(schema.string.clone()), attributes: Vec::new() });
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
                    return Err(MALFORMED);
                }
                let name = self.keys.get(self.key).ok_or("fewer keys than fields")?.clone();
                self.key += 1;
                let ty = self.ty(&field.ty, at, at + length, depth)?;
                at += length;
                members.push(Member { name, r#type: Box::new(ty), attributes: Vec::new() });
            }
            Ok(AnyType::new(AnyValue::Object(Object { members, attributes: Vec::new() })))
        }
    }
    let root = match (pql[2], schema.mutation) {
        (0, _) => schema.query,
        (1, Some(mutation)) => mutation,
        _ => return Err(MALFORMED),
    };
    let mut walk = Walk { schema, units, keys, key: 0 };
    walk.set(root, 0, count, 0)
}

/// Text in, JSON out, in one process: the query is compiled, executed
/// against `root` and its response read back, exactly as a client and a
/// service would do it across a connection.
pub fn run<Q: super::exec::Object>(
    root: &Q,
    schema: &GqlSchema,
    text: &str,
    variables: &Variables,
    handlers: Option<&CustomHandlers>,
) -> String {
    let query = match Query::new(schema, text, None, variables, handlers) {
        Ok(query) => query,
        Err(e) => return request_error(&e.to_string()),
    };
    let answer = super::exec::respond(root, &query.pql, &super::exec::Limits::default());
    query.response_json(schema, handlers, &answer).unwrap_or_else(|why| request_error(&why))
}
