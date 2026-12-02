//! PSSZ bytes straight to JSON text, for a value known only by its Schema IR.
//!
//! [`super::json::pssz_to_json`] decodes the bytes into a [`super::Value`]
//! tree and then writes the tree. A [`JsonTranscoder`] reads the type once
//! (`new`), and then walks the bytes of each value and writes its text as it
//! goes: no tree, and no allocation per value beyond the output. It is meant
//! for a client that turns many responses of one type into JSON (a browser
//! plugin, a gateway).
//!
//! The text is the text `pssz_to_json` writes, through the same
//! [`Writer`](crate::json::Writer). The type is read into two kinds of node:
//!
//! * **direct**: integers of 8 to 64 bits, floats, `bool`, enums, `string` /
//!   `utf8` over an unbounded byte list, a custom type with a registered text
//!   handler over a fixed-size wire type, optionals, lists, and records
//!   (extensible or `definitionWillNotChange`) that carry no attribute on
//!   themselves or their members, and `untagged` variants;
//! * **deferred**: everything else (variants, tuples, arrays, maps and sets,
//!   wide integers, time types, bit types, nested values, bounded types, a
//!   record with a cap, a member with a bound or an integer form, a handler
//!   that writes JSON). A deferred node's bytes are given to `pssz_to_json`,
//!   so the transcoder accepts every type that function does.
//!
//! A deferred node is sound because of what is deferred: a record's cap
//! changes the widths beneath it and a member's bound changes that member's
//! width, so the whole record is deferred in both cases; with no cap above,
//! the encoding of a type does not depend on where it is.
//!
//! Differences from `pssz_to_json`, both on the strict side: a record that
//! holds fields its type does not list is an error here (the other reports
//! `has_unknown`), and a custom type's `check` runs only where a text handler
//! is registered with it (a check alone defers the node, which runs it).
//!
//! Every read is bounds-checked: malformed bytes are an error, never a panic.

use super::json::{CustomHandlers, SchemaJsonError};
use super::{auto_width, can_be_empty, dwnc, failure, layout_of, validate_with, NestedBytes, Options, ReadLimits};
use crate::json::{JsonFormat, JsonText, Writer};
use crate::pssz::PsszResult;
use crate::pssz_schema_ir::{wire_custom_id, AnyType, AnyValue, Member, Schema};

const MAX_DEPTH: usize = 64;
/// The most nodes a type may expand to and still be prepared (the C++
/// transcoder's `max_nodes`). A schema names a type once and may refer to it
/// from many places, so a few kilobytes of schema can be millions of nodes
/// expanded; such a type is given to `pssz_to_json` whole.
const MAX_NODES: usize = 1 << 16;

type ToText = dyn Fn(&[u8]) -> PsszResult<String> + Send + Sync;
type Check = super::json::Check;

enum Node<'a> {
    Int { size: usize, signed: bool },
    Float { size: usize },
    Bool,
    Enum { size: usize, signed: bool, members: Vec<(u64, String)> },
    Text,
    /// `wire`: the wire type, when not every byte string of its size is a
    /// value of it (a bool, an enum's range, a nested custom type): the
    /// bytes are checked against it before the handler sees them.
    CustomText { size: usize, to_text: &'a ToText, check: Option<&'a Check>, wire: Option<&'a AnyType> },
    Option { selector: bool, inner: Box<Node<'a>> },
    List { element: Box<Node<'a>>, fixed: Option<usize>, width: usize },
    Record { header: bool, width: usize, fixed_size: usize, fields: Vec<Field<'a>> },
    /// An `untagged` variant: the selector byte, then the bare alternative.
    Untagged { members: Vec<Node<'a>> },
    Deferred(AnyType),
}

struct Field<'a> {
    /// `"name":` as the writer writes it, and the same after a comma.
    key: [String; 2],
    node: Node<'a>,
    /// Inline size in the fixed region; `None`: an offset slot.
    fixed: Option<usize>,
    optional: bool,
    selector: bool,
    /// Byte position in the fixed region.
    at: usize,
    /// The next field with an offset slot, whose offset ends this payload.
    next_variable: Option<usize>,
}

/// A type prepared for [`transcode`](Self::transcode).
pub struct JsonTranscoder<'a> {
    schema: &'a Schema,
    handlers: Option<&'a CustomHandlers>,
    root: Node<'a>,
    ijson: bool,
    direct: usize,
    deferred: usize,
}

struct Builder<'a> {
    schema: &'a Schema,
    handlers: Option<&'a CustomHandlers>,
    direct: usize,
    deferred: usize,
}

impl<'a> Builder<'a> {
    fn defer(&mut self, ty: &AnyType) -> Node<'a> {
        self.deferred += 1;
        Node::Deferred(ty.clone())
    }

    fn node(&mut self, input: &'a AnyType, depth: usize) -> PsszResult<Node<'a>> {
        if depth > MAX_DEPTH {
            return Err(failure("pssz transcode: type nested too deeply"));
        }
        let schema = self.schema;
        let ty = schema.resolve(input)?;
        let node = match &ty.value {
            AnyValue::Int(i) if matches!(i.bits, 8 | 16 | 32 | 64) => {
                Node::Int { size: (i.bits / 8) as usize, signed: i.isSigned }
            }
            AnyValue::Float(f) if matches!((f.exp, f.mantissa), (8, 23 | 24)) => Node::Float { size: 4 },
            AnyValue::Float(f) if matches!((f.exp, f.mantissa), (11, 52 | 53)) => Node::Float { size: 8 },
            AnyValue::Enum(e) => match &schema.resolve(&e.r#type)?.value {
                AnyValue::Int(i) if matches!(i.bits, 8 | 16 | 32 | 64) => Node::Enum {
                    size: (i.bits / 8) as usize,
                    signed: i.isSigned,
                    members: e.members.iter().map(|m| (m.value, m.name.clone())).collect(),
                },
                _ => return Ok(self.defer(ty)),
            },
            AnyValue::Custom(c) if c.id == "bool" => match &schema.resolve(&c.r#type)?.value {
                AnyValue::Int(i) if i.bits == 1 || i.bits == 8 => Node::Bool,
                _ => return Ok(self.defer(ty)),
            },
            AnyValue::Custom(c) if c.id == "string" || c.id == "utf8" => {
                match &schema.resolve(&c.r#type)?.value {
                    AnyValue::List(l)
                        if matches!(&schema.resolve(&l.r#type)?.value,
                                    AnyValue::Int(i) if i.bits == 8 && !i.isSigned) =>
                    {
                        Node::Text
                    }
                    _ => return Ok(self.defer(ty)),
                }
            }
            AnyValue::Custom(c)
                if wire_custom_id(&c.id)
                    || c.id == "box"
                    || c.id == "json"
                    || crate::time::reserved_time_schema_id(&c.id) =>
            {
                return Ok(self.defer(ty))
            }
            AnyValue::Custom(c) => {
                let handlers = self.handlers;
                match handlers.and_then(|all| all.find(&c.id)) {
                    None if handlers.is_some_and(|all| all.strict) => return Ok(self.defer(ty)),
                    // No handler: the text of the inner type.
                    None => return self.node(&c.r#type, depth + 1),
                    Some(handler) => match (&handler.to_json, &handler.to_text) {
                        (None, Some(to_text)) => {
                            let layout = layout_of(schema, &c.r#type)?;
                            if !layout.fixed || layout.size == 0 {
                                return Ok(self.defer(ty));
                            }
                            Node::CustomText {
                                size: layout.size,
                                to_text: to_text.as_ref(),
                                check: handler.check.as_deref(),
                                wire: (!any_bytes(schema, &c.r#type, 0)?).then_some(&*c.r#type),
                            }
                        }
                        (None, None) if handler.check.is_none() => return self.node(&c.r#type, depth + 1),
                        _ => return Ok(self.defer(ty)),
                    },
                }
            }
            AnyValue::Option(o) => Node::Option {
                selector: can_be_empty(schema, &o.r#type, 0)?,
                inner: Box::new(self.node(&o.r#type, depth + 1)?),
            },
            AnyValue::List(l) => {
                let layout = layout_of(schema, &l.r#type)?;
                if layout.fixed && layout.size == 0 {
                    return Ok(self.defer(ty));
                }
                Node::List {
                    element: Box::new(self.node(&l.r#type, depth + 1)?),
                    fixed: layout.fixed.then_some(layout.size),
                    width: if layout.fixed { 0 } else { auto_width(schema, ty)? },
                }
            }
            AnyValue::Variant(v)
                if v.attributes.len() == 1
                    && v.attributes[0].name == "untagged"
                    && v.members.len() <= 256
                    && v.members.iter().all(|m| m.attributes.is_empty()) =>
            {
                let mut members = Vec::with_capacity(v.members.len());
                for member in &v.members {
                    members.push(self.node(&member.r#type, depth + 1)?);
                }
                Node::Untagged { members }
            }
            AnyValue::Struct(s) if s.attributes.is_empty() => {
                return self.record(ty, &s.members, false, depth)
            }
            AnyValue::Object(o) if o.attributes.is_empty() => return self.record(ty, &o.members, true, depth),
            AnyValue::Object(o) if o.attributes.len() == 1 && dwnc(&o.attributes) => {
                return self.record(ty, &o.members, false, depth)
            }
            _ => return Ok(self.defer(ty)),
        };
        self.direct += 1;
        Ok(node)
    }

    fn record(
        &mut self,
        ty: &'a AnyType,
        members: &'a [Member],
        header: bool,
        depth: usize,
    ) -> PsszResult<Node<'a>> {
        if members.iter().any(|m| !m.attributes.is_empty()) {
            return Ok(self.defer(ty));
        }
        let width = auto_width(self.schema, ty)?;
        let mut fields = Vec::with_capacity(members.len());
        let mut at = 0usize;
        for member in members {
            let layout = layout_of(self.schema, &member.r#type)?;
            let fixed = layout.fixed.then_some(layout.size);
            let key = |first: bool| -> PsszResult<String> {
                let mut w = Writer::new(false);
                w.key(&member.name, first).map_err(|_| failure("pssz transcode: a member name that has no JSON text"))?;
                String::from_utf8(w.into_bytes()).map_err(|_| failure("pssz transcode: a member name that is not UTF-8"))
            };
            fields.push(Field {
                key: [key(true)?, key(false)?],
                node: self.node(&member.r#type, depth + 1)?,
                fixed,
                optional: layout.optional,
                selector: layout.selector,
                at,
                next_variable: None,
            });
            at = at
                .checked_add(fixed.unwrap_or(width))
                .ok_or(failure("pssz transcode: record size overflow"))?;
        }
        let mut next = None;
        for (i, field) in fields.iter_mut().enumerate().rev() {
            field.next_variable = next;
            if field.fixed.is_none() {
                next = Some(i);
            }
        }
        self.direct += 1;
        Ok(Node::Record { header, width, fixed_size: at, fields })
    }
}

/// The deepest nesting of a value of `ty`; `None` when the type is recursive
/// (or names a type the schema does not have), or expands to more than
/// `MAX_NODES` nodes (`steps` counts them).
fn static_depth<'a>(
    schema: &'a Schema,
    ty: &'a AnyType,
    active: &mut Vec<&'a str>,
    depth: usize,
    steps: &mut usize,
) -> Option<usize> {
    *steps += 1;
    if depth > MAX_DEPTH || *steps > MAX_NODES {
        return None;
    }
    let mut deepest = depth;
    let mut child = |ty: &'a AnyType, active: &mut Vec<&'a str>| -> Option<()> {
        deepest = deepest.max(static_depth(schema, ty, active, depth + 1, steps)?);
        Some(())
    };
    match &ty.value {
        AnyValue::Type(t) => {
            if active.contains(&t.r#type.as_str()) {
                return None;
            }
            active.push(&t.r#type);
            let inner =
                schema.get(&t.r#type).and_then(|inner| static_depth(schema, inner, active, depth, steps));
            active.pop();
            return inner;
        }
        AnyValue::Int(_) | AnyValue::Float(_) => (),
        AnyValue::Struct(s) => {
            for m in &s.members {
                child(&m.r#type, active)?;
            }
        }
        AnyValue::Object(o) => {
            for m in &o.members {
                child(&m.r#type, active)?;
            }
        }
        AnyValue::Variant(v) => {
            for m in &v.members {
                child(&m.r#type, active)?;
            }
        }
        AnyValue::Tuple(t) => {
            for m in &t.members {
                child(m, active)?;
            }
        }
        AnyValue::Array(a) => child(&a.r#type, active)?,
        AnyValue::List(l) => child(&l.r#type, active)?,
        AnyValue::BoundedList(l) => child(&l.r#type, active)?,
        AnyValue::Option(o) => child(&o.r#type, active)?,
        AnyValue::Nested(n) => child(&n.r#type, active)?,
        AnyValue::Custom(c) => child(&c.r#type, active)?,
        AnyValue::Enum(e) => child(&e.r#type, active)?,
        AnyValue::Resource(_) => return None,
    }
    Some(deepest)
}

/// Whether every byte string of the size of `ty` (a fixed-size type) is a
/// value of it: whole-byte integers, and arrays and fixed records of them.
fn any_bytes(schema: &Schema, ty: &AnyType, depth: usize) -> PsszResult<bool> {
    if depth > 32 {
        return Ok(false);
    }
    Ok(match &schema.resolve(ty)?.value {
        AnyValue::Int(i) => i.bits >= 8 && i.bits % 8 == 0,
        AnyValue::Array(a) => any_bytes(schema, &a.r#type, depth + 1)?,
        AnyValue::Struct(s) => {
            for member in &s.members {
                if !any_bytes(schema, &member.r#type, depth + 1)? {
                    return Ok(false);
                }
            }
            s.attributes.is_empty()
        }
        _ => false,
    })
}

fn malformed(what: &'static str) -> SchemaJsonError {
    failure(what).into()
}

fn offset(bytes: &[u8], at: usize, width: usize) -> Result<usize, SchemaJsonError> {
    let slot = at
        .checked_add(width)
        .and_then(|end| bytes.get(at..end))
        .ok_or_else(|| malformed("pssz transcode: an offset slot lies outside the value"))?;
    Ok(slot.iter().rev().fold(0usize, |acc, byte| (acc << 8) | usize::from(*byte)))
}

impl<'a> JsonTranscoder<'a> {
    /// Reads `root` once. `F` selects JSON or I-JSON text; `handlers` are
    /// those `pssz_to_json_with` would be given.
    pub fn new<F: JsonFormat>(
        schema: &'a Schema,
        root: &'a AnyType,
        handlers: Option<&'a CustomHandlers>,
    ) -> PsszResult<Self> {
        schema.check_ir_version()?;
        let mut builder = Builder { schema, handlers, direct: 0, deferred: 0 };
        // The depth limit of `pssz_to_json` counts the levels of one value.
        // A deferred node starts that count again, so a type that can nest
        // near the limit (a recursive type, through a box) is deferred whole:
        // then the limit is the other function's, exactly.
        let root = match static_depth(schema, root, &mut Vec::new(), 0, &mut 0) {
            Some(depth) if depth <= MAX_DEPTH / 2 => builder.node(root, 0)?,
            _ => builder.defer(root),
        };
        Ok(Self {
            schema,
            handlers,
            root,
            ijson: F::IJSON,
            direct: builder.direct,
            deferred: builder.deferred,
        })
    }

    /// How many nodes of the type are written directly, and how many are
    /// given to `pssz_to_json`.
    pub fn nodes(&self) -> (usize, usize) {
        (self.direct, self.deferred)
    }

    /// Appends the JSON text of the value `bytes` to `out`. On an error `out`
    /// is returned to its length on entry.
    pub fn transcode(&self, bytes: &[u8], out: &mut Vec<u8>) -> Result<(), SchemaJsonError> {
        self.transcode_within(bytes, out, &ReadLimits::default())
    }

    /// [`JsonTranscoder::transcode`], reading under `limits` (counted down
    /// here: one budget for the value, and for whatever else the caller
    /// reads with the same `limits`).
    pub fn transcode_within(
        &self,
        bytes: &[u8],
        out: &mut Vec<u8>,
        limits: &ReadLimits,
    ) -> Result<(), SchemaJsonError> {
        let start = out.len();
        let mut writer = Writer::appending(std::mem::take(out), self.ijson);
        let result = self.write(&self.root, bytes, &mut writer, 0, limits);
        *out = writer.into_bytes();
        if result.is_err() {
            out.truncate(start);
        }
        result
    }

    /// The JSON text of the value `bytes`.
    pub fn to_json(&self, bytes: &[u8]) -> Result<String, SchemaJsonError> {
        let mut out = Vec::with_capacity(bytes.len() * 2);
        self.transcode(bytes, &mut out)?;
        String::from_utf8(out).map_err(|_| malformed("json: string is not valid UTF-8"))
    }

    fn write(
        &self,
        node: &Node<'a>,
        bytes: &[u8],
        w: &mut Writer,
        depth: usize,
        limits: &ReadLimits,
    ) -> Result<(), SchemaJsonError> {
        if depth > MAX_DEPTH {
            return Err(malformed("json: max depth exceeded"));
        }
        match node {
            Node::Int { size, signed } => {
                if bytes.len() != *size {
                    return Err(malformed("pssz transcode: an integer of the wrong size"));
                }
                let mut wide = [if *signed && bytes[*size - 1] & 0x80 != 0 { 0xff } else { 0u8 }; 8];
                wide[..*size].copy_from_slice(bytes);
                match (*signed, *size) {
                    (false, 8) => u64::from_le_bytes(wide).write_json(w)?,
                    (false, _) => (u64::from_le_bytes(wide) as u32).write_json(w)?,
                    (true, 8) => i64::from_le_bytes(wide).write_json(w)?,
                    (true, _) => (i64::from_le_bytes(wide) as i32).write_json(w)?,
                }
            }
            Node::Float { size } => match (*size, bytes.len()) {
                (4, 4) => f32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]).write_json(w)?,
                (8, 8) => {
                    let mut raw = [0u8; 8];
                    raw.copy_from_slice(bytes);
                    f64::from_le_bytes(raw).write_json(w)?
                }
                _ => return Err(malformed("pssz transcode: a float of the wrong size")),
            },
            Node::Bool => match bytes {
                [0] => false.write_json(w)?,
                [1] => true.write_json(w)?,
                _ => return Err(malformed("pssz transcode: a bool that is not 0 or 1")),
            },
            Node::Enum { size, signed, members } => {
                if bytes.len() != *size {
                    return Err(malformed("pssz transcode: an enum of the wrong size"));
                }
                let mut wide = [if *signed && bytes[*size - 1] & 0x80 != 0 { 0xff } else { 0u8 }; 8];
                wide[..*size].copy_from_slice(bytes);
                let bits = u64::from_le_bytes(wide);
                match members.iter().find(|(value, _)| *value == bits) {
                    Some((_, name)) => w.string(name.as_bytes())?,
                    None => return self.write(&Node::Int { size: *size, signed: *signed }, bytes, w, depth, limits),
                }
            }
            Node::Text => w.string(bytes)?,
            Node::CustomText { size, to_text, check, wire } => {
                if bytes.len() != *size {
                    return Err(malformed("pssz transcode: a custom value of the wrong size"));
                }
                if let Some(wire) = wire {
                    let options = Options { handlers: self.handlers, nested: NestedBytes::Typed, limits: Some(limits) };
                    if validate_with(self.schema, wire, bytes, options)? {
                        return Err(malformed("pssz transcode: a record with fields its type does not list"));
                    }
                }
                if let Some(check) = check {
                    check(bytes)?;
                }
                let text =
                    to_text(bytes).map_err(|_| malformed("json: custom handler has no text for the value"))?;
                w.string(text.as_bytes())?;
            }
            Node::Option { selector, inner } => match (*selector, bytes) {
                (true, [0]) | (false, []) => w.raw("null"),
                (true, [1, rest @ ..]) => self.write(inner, rest, w, depth + 1, limits)?,
                (true, _) => return Err(malformed("pssz transcode: an optional selector that is not 0 or 1")),
                (false, _) => self.write(inner, bytes, w, depth + 1, limits)?,
            },
            Node::List { element, fixed: Some(size), .. } => {
                if bytes.len() % *size != 0 {
                    return Err(malformed("pssz transcode: a list that is not a whole number of elements"));
                }
                w.raw("[");
                for (i, item) in bytes.chunks_exact(*size).enumerate() {
                    if i > 0 {
                        w.raw(",");
                    }
                    self.write(element, item, w, depth + 1, limits)?;
                }
                w.raw("]");
            }
            Node::List { element, fixed: None, width } => {
                w.raw("[");
                if !bytes.is_empty() {
                    let table = offset(bytes, 0, *width)?;
                    if table == 0 || table % *width != 0 || table > bytes.len() {
                        return Err(malformed("pssz transcode: a malformed list offset table"));
                    }
                    let count = table / *width;
                    let mut start = table;
                    for i in 0..count {
                        let end = if i + 1 < count { offset(bytes, (i + 1) * *width, *width)? } else { bytes.len() };
                        if end < start || end > bytes.len() {
                            return Err(malformed("pssz transcode: list offsets out of order"));
                        }
                        if i > 0 {
                            w.raw(",");
                        }
                        self.write(element, &bytes[start..end], w, depth + 1, limits)?;
                        start = end;
                    }
                }
                w.raw("]");
            }
            Node::Record { header, width, fixed_size, fields } => {
                // `body`: the fixed region and the payloads; `written`: the
                // bytes of the fixed region the writer wrote.
                let (body, written) = if *header {
                    let written = offset(bytes, 0, *width)?;
                    (&bytes[*width..], written)
                } else {
                    (bytes, *fixed_size)
                };
                if written > body.len() || written > *fixed_size {
                    return Err(malformed(if written > body.len() {
                        "pssz transcode: a record header past the end of the record"
                    } else {
                        "pssz transcode: a record with fields its type does not list"
                    }));
                }
                let mut heap = written;  // where the next payload must start
                let mut last_absent = false;
                w.raw("{");
                for (i, field) in fields.iter().enumerate() {
                    w.raw(&field.key[usize::from(i != 0)]);
                    let slot = field.fixed.unwrap_or(*width);
                    // A field of no bytes is there whatever was written.
                    if field.at >= written && slot != 0 {
                        // Not written: a pruned trailing optional.
                        if !field.optional {
                            return Err(malformed("pssz transcode: a record without a required field"));
                        }
                        w.raw("null");
                        continue;
                    }
                    if field.at + slot > written {
                        return Err(malformed("pssz transcode: a record header that cuts a field"));
                    }
                    match field.fixed {
                        Some(size) => {
                            self.write(&field.node, &body[field.at..field.at + size], w, depth + 1, limits)?;
                            last_absent = false;
                        }
                        None => {
                            let start = offset(body, field.at, *width)?;
                            let end = match field.next_variable.map(|next| &fields[next]) {
                                Some(next) if next.at < written => offset(body, next.at, *width)?,
                                _ => body.len(),
                            };
                            if start != heap || end < start || end > body.len() {
                                return Err(malformed("pssz transcode: record offsets out of order"));
                            }
                            let payload = &body[start..end];
                            last_absent = field.optional
                                && if field.selector { payload == [0] } else { payload.is_empty() };
                            self.write(&field.node, payload, w, depth + 1, limits)?;
                            heap = end;
                        }
                    }
                }
                if heap != body.len() {
                    return Err(malformed("pssz transcode: bytes after the last field of a record"));
                }
                if *header && last_absent {
                    return Err(malformed("pssz transcode: a trailing absent optional that was not pruned"));
                }
                w.raw("}");
            }
            Node::Untagged { members } => match bytes.split_first() {
                Some((selector, payload)) if usize::from(*selector) < members.len() => {
                    self.write(&members[usize::from(*selector)], payload, w, depth + 1, limits)?
                }
                _ => return Err(malformed("pssz transcode: a variant selector out of range")),
            },
            Node::Deferred(ty) => {
                let text = if self.ijson {
                    super::json::pssz_to_json_within::<crate::IJson>(self.schema, ty, bytes, self.handlers, limits)
                } else {
                    super::json::pssz_to_json_within::<crate::Json>(self.schema, ty, bytes, self.handlers, limits)
                }?;
                if text.1 {
                    return Err(malformed("pssz transcode: a record with fields its type does not list"));
                }
                w.raw(&text.0);
            }
        }
        Ok(())
    }
}
