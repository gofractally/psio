#pragma once
//
// psio/graphql/pql_schema.hpp — the GraphQL schema of a service, as data.
//
// What a client needs to turn query text into pql and a PSSZ response into
// JSON, and nothing a service needs to answer a query (a service runs the
// handlers its types generate). It is a PSSZ value: a service publishes it,
// a client reads it. The Rust library has the same records
// (rust/psio/src/graphql/schema.rs) and the two write the same bytes, so a
// client in one language reads the schema of a service in the other.
//
// An object type is a list of slots: its fields in declaration order, then
// its methods. A field the type hides keeps its slot and has no entry.

#include <psio/pssz.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_ir.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace psio::graphql::pql
{
   struct field_type;

   // A value with no selection set: its GraphQL scalar name and wire type.
   struct leaf_type
   {
      std::string   name;
      psio::AnyType wire;
      friend bool   operator==(const leaf_type&, const leaf_type&) = default;
   };
   PSIO_REFLECT(leaf_type, name, wire)

   // An index into published_schema::objects / unions.
   struct object_ref
   {
      std::uint32_t index = 0;
      friend bool   operator==(const object_ref&, const object_ref&) = default;
   };
   PSIO_REFLECT(object_ref, transparent(), index)
   struct union_ref
   {
      std::uint32_t index = 0;
      friend bool   operator==(const union_ref&, const union_ref&) = default;
   };
   PSIO_REFLECT(union_ref, transparent(), index)

   struct option_of
   {
      psio::schema_types::Box<field_type> type;
      friend bool operator==(const option_of&, const option_of&) = default;
   };
   struct list_of
   {
      psio::schema_types::Box<field_type> type;
      friend bool operator==(const list_of&, const list_of&) = default;
   };

   // What a field holds.
   struct field_type
   {
      std::variant<leaf_type, object_ref, union_ref, option_of, list_of> value;
      friend bool operator==(const field_type&, const field_type&) = default;
   };
   PSIO_REFLECT(option_of, transparent(), type)
   PSIO_REFLECT(list_of, transparent(), type)
   PSIO_REFLECT(field_type, transparent(), value)

   struct argument
   {
      std::string   name;
      psio::AnyType type;       // the wire type (of the inner value when optional)
      std::string   type_name;  // the GraphQL type, without the outer `!`
      bool          optional = false;
      friend bool   operator==(const argument&, const argument&) = default;
   };
   PSIO_REFLECT(argument, name, type, type_name, optional)

   struct field
   {
      std::string           name;
      field_type            type;
      std::vector<argument> args;
      // What a query that uses the field folds into its signature: a
      // constant of the service's code that changes when the field does.
      std::uint64_t signature = 0;
      friend bool   operator==(const field&, const field&) = default;
   };
   PSIO_REFLECT(field, name, type, args, signature)

   struct object_type
   {
      std::string                       name;
      std::vector<std::optional<field>> slots;  // by slot; nullopt: hidden
      friend bool operator==(const object_type&, const object_type&) = default;
   };
   PSIO_REFLECT(object_type, name, slots)

   struct union_type
   {
      std::string                name;
      std::vector<std::uint32_t> members;  // object indices, by the index a response carries
      friend bool operator==(const union_type&, const union_type&) = default;
   };
   PSIO_REFLECT(union_type, name, members)

   struct published_schema
   {
      psio::Schema                 ir;        // the named wire types
      std::vector<object_type>     objects;
      std::vector<union_type>      unions;
      std::uint32_t                query = 0;
      std::optional<std::uint32_t> mutation;
      psio::AnyType                string;    // the wire type of String (`__typename`)
      friend bool operator==(const published_schema&, const published_schema&) = default;
   };
   PSIO_REFLECT(published_schema, ir, objects, unions, query, mutation, string)
}  // namespace psio::graphql::pql
