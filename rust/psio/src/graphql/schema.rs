//! The GraphQL schema of a service, as data.
//!
//! A [`GqlSchema`] is what a client needs to turn query text into pql and a
//! PSSZ response into JSON, and nothing a service needs to answer a query: a
//! service runs the handlers its types generate. It is built from the Rust
//! types ([`schema_of`]) and is itself a PSSZ value, so it can be stored
//! beside the code it describes.
//!
//! An object type is a list of *slots*: its fields in declaration order, then
//! its methods. A field the type hides (`#[graphql(skip)]`) keeps its slot
//! and has no entry, so a slot is a stable index into the type's handlers.
//!
//! **Descriptions are not part of the published schema.** A type, a field
//! and an argument may carry a description, a field a deprecation reason, a
//! scalar a description and the URL of its specification. They are read by
//! [`to_sdl`](super::to_sdl) and by introspection and by nothing else: they
//! are not in the bytes of [`GqlSchema::to_bytes`] (the schema a query is
//! compiled against is as small with them as without), not in a field's
//! signature, and so not in a prepared query's. A schema read from bytes has
//! none; [`GqlSchema::describe`] gives it those of the service's SDL text.

use crate::pssz::PsszResult;
use crate::pssz_schema_ir::{AnyType, Schema, SchemaBuilder};
use crate::{PsszPack, PsszUnpack};
use std::collections::HashMap;

/// What a field holds.
#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub enum FieldType {
    /// A value with no selection set: its GraphQL scalar name and wire type.
    Leaf { name: String, wire: AnyType },
    /// An object: an index into [`GqlSchema::objects`].
    Object(u32),
    /// One of several objects: an index into [`GqlSchema::unions`].
    Union(u32),
    Option(Box<FieldType>),
    List(Box<FieldType>),
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub struct Arg {
    pub name: String,
    /// The wire type of the value (of the inner value when `optional`).
    pub ty: AnyType,
    /// The GraphQL type of the value, without the outer `!` (`Int`, `[String!]`).
    pub type_name: String,
    /// May be left out or null.
    pub optional: bool,
    /// What the argument is. Not in the schema's bytes.
    #[psio(skip)]
    pub description: Option<String>,
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub struct Field {
    pub name: String,
    pub ty: FieldType,
    pub args: Vec<Arg>,
    /// What a query that uses the field folds into its signature
    /// (`exec::fold`): a constant of the service's code that changes when
    /// the field's name, type or arguments do.
    pub signature: u64,
    /// What the field is. Not in the schema's bytes, nor in `signature`.
    #[psio(skip)]
    pub description: Option<String>,
    /// Why the field should no longer be used, when it is deprecated. Not
    /// in the schema's bytes, nor in `signature`.
    #[psio(skip)]
    pub deprecation: Option<String>,
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub struct ObjectType {
    pub name: String,
    /// By slot; `None`: a hidden slot.
    pub slots: Vec<Option<Field>>,
    /// What the type is. Not in the schema's bytes.
    #[psio(skip)]
    pub description: Option<String>,
}

impl ObjectType {
    /// The slot and the field named `name`.
    pub fn field(&self, name: &str) -> Option<(u16, &Field)> {
        self.slots
            .iter()
            .enumerate()
            .find_map(|(slot, f)| f.as_ref().filter(|f| f.name == name).map(|f| (slot as u16, f)))
    }
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub struct UnionType {
    pub name: String,
    /// The member object types, by the index a response carries.
    pub members: Vec<u32>,
    /// What the union is. Not in the schema's bytes.
    #[psio(skip)]
    pub description: Option<String>,
}

/// What is said about a scalar: the model has scalars only as the names of
/// leaves, so this is beside them. Not in the schema's bytes.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct ScalarDoc {
    pub name: String,
    pub description: Option<String>,
    /// The URL of the scalar's specification (`@specifiedBy(url: ..)`,
    /// `specifiedByURL`).
    pub specified_by: Option<String>,
}

#[derive(Clone, Debug, PartialEq, PsszPack, PsszUnpack)]
#[psio(crate = "crate")]
pub struct GqlSchema {
    /// The named wire types the leaves and arguments refer to.
    pub ir: Schema,
    pub objects: Vec<ObjectType>,
    pub unions: Vec<UnionType>,
    /// The query root, an index into `objects`.
    pub query: u32,
    /// The mutation root, when the service has one.
    pub mutation: Option<u32>,
    /// The wire type of `String` (what `__typename` is).
    pub string: AnyType,
    /// The scalars something is said about, in order of first use. Not in
    /// the schema's bytes.
    #[psio(skip)]
    pub scalars: Vec<ScalarDoc>,
}

impl GqlSchema {
    /// The schema as the bytes a service publishes.
    pub fn to_bytes(&self) -> PsszResult<Vec<u8>> {
        crate::pssz::try_encode::<crate::pssz::Pssz, Self>(self)
    }
    /// A schema from the bytes a service publishes. The bytes are not
    /// trusted: every index in the schema is checked here, so that a schema
    /// that loads can be compiled against without one being out of range.
    pub fn from_bytes(bytes: &[u8]) -> PsszResult<Self> {
        let schema = crate::pssz::decode_strict::<crate::pssz::Pssz, Self>(bytes)?;
        schema.check()?;
        Ok(schema)
    }

    /// What is said about the scalar `name`, if anything is.
    pub fn scalar_doc(&self, name: &str) -> Option<&ScalarDoc> {
        self.scalars.iter().find(|scalar| scalar.name == name)
    }

    /// Takes away everything said about the schema: every description,
    /// deprecation and specification URL.
    pub fn undescribe(&mut self) {
        for object in &mut self.objects {
            object.description = None;
            for field in object.slots.iter_mut().flatten() {
                field.description = None;
                field.deprecation = None;
                for arg in &mut field.args {
                    arg.description = None;
                }
            }
        }
        for union in &mut self.unions {
            union.description = None;
        }
        self.scalars.clear();
    }

    /// The schema with nothing said about it: what
    /// [`GqlSchema::from_bytes`] gives for the bytes of `self`.
    pub fn undescribed(mut self) -> Self {
        self.undescribe();
        self
    }

    /// Whether anything is said about the schema.
    pub fn is_described(&self) -> bool {
        !self.scalars.is_empty()
            || self.unions.iter().any(|union| union.description.is_some())
            || self.objects.iter().any(|object| {
                object.description.is_some()
                    || object.slots.iter().flatten().any(|field| {
                        field.description.is_some()
                            || field.deprecation.is_some()
                            || field.args.iter().any(|arg| arg.description.is_some())
                    })
            })
    }

    fn check(&self) -> PsszResult<()> {
        let bad = || crate::pssz::PsszError::new("graphql: a schema index is out of range");
        let objects = self.objects.len() as u64;
        let unions = self.unions.len() as u64;
        if u64::from(self.query) >= objects || self.mutation.is_some_and(|m| u64::from(m) >= objects) {
            return Err(bad());
        }
        fn field_type(ty: &FieldType, objects: u64, unions: u64, depth: u32) -> bool {
            match ty {
                FieldType::Leaf { .. } => true,
                FieldType::Object(index) => u64::from(*index) < objects,
                FieldType::Union(index) => u64::from(*index) < unions,
                FieldType::Option(inner) | FieldType::List(inner) => {
                    depth < 64 && field_type(inner, objects, unions, depth + 1)
                }
            }
        }
        for object in &self.objects {
            if object.slots.len() > 0x0FFF
                || object.slots.iter().flatten().any(|f| f.args.len() > 32 || !field_type(&f.ty, objects, unions, 0))
            {
                return Err(bad());
            }
        }
        if self.unions.iter().any(|u| u.members.len() > 255 || u.members.iter().any(|m| u64::from(*m) >= objects)) {
            return Err(bad());
        }
        Ok(())
    }
}

/// Collects the types reachable from a root.
pub struct Registry {
    pub ir: SchemaBuilder,
    objects: Vec<ObjectType>,
    unions: Vec<UnionType>,
    object_names: HashMap<String, (u32, String)>,
    union_names: HashMap<String, u32>,
    scalars: Vec<ScalarDoc>,
}

/// A Rust type's name without the references in it: `Connection<&Row>` and
/// `Connection<Row>` are one GraphQL type.
fn rust_name<T: ?Sized>() -> String {
    std::any::type_name::<T>().replace('&', "")
}

impl Registry {
    /// The index of the object type `T`, describing it on first use.
    pub fn object<T: super::exec::Object>(&mut self) -> PsszResult<u32> {
        let name = T::type_name().into_owned();
        if let Some((index, rust)) = self.object_names.get(&name) {
            // One GraphQL name, one type: two that share a name would be
            // merged into whichever was seen first.
            if *rust != rust_name::<T>() {
                return Err(crate::pssz::PsszError::from(format!(
                    "graphql: the types {rust} and {} both have the GraphQL name {name}",
                    rust_name::<T>()
                )));
            }
            return Ok(*index);
        }
        // Reserve the index first: a type may hold itself through a list.
        let index = self.objects.len() as u32;
        self.object_names.insert(name.clone(), (index, rust_name::<T>()));
        self.objects.push(ObjectType { name, slots: Vec::new(), description: T::description() });
        let slots = T::slots(self)?;
        self.objects[index as usize].slots = slots;
        Ok(index)
    }
    /// The index of the union type `T`.
    pub fn union<T: super::exec::Union>(&mut self) -> PsszResult<u32> {
        let name = T::union_name().into_owned();
        if let Some(index) = self.union_names.get(&name) {
            return Ok(*index);
        }
        let index = self.unions.len() as u32;
        self.union_names.insert(name.clone(), index);
        self.unions.push(UnionType { name, members: Vec::new(), description: T::union_description() });
        let members = T::members(self)?;
        self.unions[index as usize].members = members;
        Ok(index)
    }
    /// Notes what a scalar's declaration says about it
    /// (`graphql_scalar!(.., doc = .., specified_by = ..)`). The first to
    /// say something about a name is kept.
    pub fn describe_scalar(&mut self, name: &str, description: Option<&str>, specified_by: Option<&str>) {
        if (description.is_some() || specified_by.is_some()) && !self.scalars.iter().any(|scalar| scalar.name == name) {
            self.scalars.push(ScalarDoc {
                name: name.into(),
                description: description.map(String::from),
                specified_by: specified_by.map(String::from),
            });
        }
    }
}

fn registry() -> Registry {
    Registry {
        ir: SchemaBuilder::new(),
        objects: Vec::new(),
        unions: Vec::new(),
        object_names: HashMap::new(),
        union_names: HashMap::new(),
        scalars: Vec::new(),
    }
}

fn finish(mut registry: Registry, query: u32, mutation: Option<u32>) -> PsszResult<GqlSchema> {
    let string = <String as crate::pssz_schema_ir::ToPsszSchema>::schema(&mut registry.ir)?;
    Ok(GqlSchema {
        ir: registry.ir.finish(),
        objects: registry.objects,
        unions: registry.unions,
        query,
        mutation,
        string,
        scalars: registry.scalars,
    })
}

/// The schema whose query root is `Q`.
pub fn schema_of<Q: super::exec::Object>() -> PsszResult<GqlSchema> {
    let mut registry = registry();
    let query = registry.object::<Q>()?;
    finish(registry, query, None)
}

/// The schema with the query root `Q` and the mutation root `M`.
pub fn schema_with_mutation<Q: super::exec::Object, M: super::exec::Object>() -> PsszResult<GqlSchema> {
    let mut registry = registry();
    let query = registry.object::<Q>()?;
    let mutation = registry.object::<M>()?;
    finish(registry, query, Some(mutation))
}
