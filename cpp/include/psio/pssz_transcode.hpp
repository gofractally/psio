#pragma once
//
// psio/pssz_transcode.hpp — PSSZ bytes straight to JSON / I-JSON text, for a
// value known only by its Schema IR.
//
//   psio::pssz_ir::JsonTranscoder reader(schema, root, &handlers);   // once
//   reader.transcode(psio::ijson{}, bytes, text);                    // per value
//
// pssz_to_json (pssz_ir_json.hpp) decodes the bytes into a Value tree and
// then writes the tree. A JsonTranscoder reads the type once, and then walks
// the bytes of each value and writes its text as it goes: no tree, and no
// allocation per value beyond the output. It is meant for a client that
// turns many values of one type into text (the answers to one query:
// graphql/pql_client.hpp). The C++ counterpart of Rust's
// pssz_dynamic::transcode::JsonTranscoder.
//
// The text is the text pssz_to_json writes, and a value is accepted exactly
// when pssz_to_json accepts it (the message of an error may differ). The
// type is read into two kinds of node:
//
//   direct     integers of 8 to 128 bits and unsigned of 256, floats, bool,
//              char, enums over an integer of 8 to 64 bits, the time types,
//              "string" / "utf8" over an unbounded list, "hex" over an
//              unbounded list or an array, optionals, unbounded lists,
//              `untagged` variants, and
//              records (Struct, Object, extensible or
//              definitionWillNotChange) with no attribute that the bytes or
//              the text depend on, on themselves or on a member. A custom
//              type with no handler is its inner type; one whose handler has
//              `to_text` (and no `to_json`) over a plain fixed-size wire
//              type — an integer of 8 to 128 bits, bool, char, a "hex" byte
//              array, or a fixed record (Struct, definitionWillNotChange
//              Object) of those — is the handler's text.
//   deferred   everything else: tagged variants, tuples, arrays, bounded
//              lists and strings, maps and sets, bit types, 1-bit integers,
//              a time point whose unit has no text, "json", "box", Nested, a
//              record with `maxDynamicData` / `maxFields` / `tuple`, a
//              member with `lengthBound` / `jsonInt` / `ijsonInt`, a custom
//              type whose handler writes JSON, has only a `check`, or has a
//              text over any other wire type, and every custom type under
//              `require_all` that has no handler. The bytes of a deferred
//              node are given to pssz_to_json.
//
// Why a deferred node reads as it would in place. What the codec carries
// from a value's surroundings into its reading is the cap of the nearest
// record above it (which narrows the offsets beneath), the lengthBound of
// the member it is (which selects a list's offset width), the integer form
// of that member, and the depth. Every record above a deferred node is a
// direct one: no cap, no member attribute. The depth limit counts the levels
// of one value and a deferred node starts the count again, so a type that
// could nest deeper than half the limit — or is recursive — is deferred
// WHOLE: then every limit is pssz_to_json's own. So is a type whose
// metadata the codec refuses (pssz_to_json refuses every value of it), and a
// type too large to prepare.
//
// Unknown appended optional fields are accepted, dropped from the text and
// reported through `has_unknown`, as pssz_to_json does: a record is split
// into its fields by the function the codec uses
// (detail/pssz_record_layout.hpp).
//
// The registry of custom handlers is looked at again on every call: the ids
// the prepared type depends on must be registered as they were (a text
// handler still a text handler, an id with no handler still without one,
// `require_all` unchanged). When they are not — `current()` is false — the
// whole value is given to pssz_to_json, which is right for any registry. A
// JsonTranscoder holds no pointer into the schema or into the registry; it
// holds the two addresses, and both objects must be alive, and the schema
// unchanged, when transcode() is called.
//
// Every read is bounds-checked; recursion follows the prepared type, which
// is finite and at most half the depth limit deep. The JsonNames form of
// pssz_to_json (handlers bound per node) has no counterpart here.

#include <psio/detail/pssz_record_layout.hpp>
#include <psio/pssz_ir_json.hpp>

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace psio::pssz_ir
{
namespace transcode_detail
{
namespace st = ::psio::schema_types;

// The deepest a type may nest and still be read directly (see the header).
inline constexpr std::size_t max_static_depth = kMaxValidationDepth / 2;
// The nodes one type may be prepared into, and the steps of the walk that
// measures its depth: past either the type is deferred whole.
inline constexpr std::size_t max_nodes = std::size_t{1} << 16;

enum class kind : std::uint8_t
{
   deferred,
   integer,
   wide,        // 128 bits
   u256,
   floating,
   boolean,
   enumeration,
   text,
   bytes,       // "hex"
   time_point,
   custom_text,
   option,
   fixed_list,
   list,
   record,
   untagged,
};

struct Node
{
   kind what = kind::deferred;
   bool is_signed = false;  // integer, enumeration
   bool selector = false;   // option: a selector byte precedes the value
   bool utf8 = false;       // text: "utf8" (checked on read), not a raw "string"
   bool stable = false;     // record: no header
   bool exact = false;      // bytes: an array, `size` bytes long
   int digits = 0;          // time_point: fraction digits of its unit
   std::uint8_t width = 0;  // record, list: the offset width
   // integer, wide, u256, floating, enumeration, time_point, custom_text:
   // the bytes of a value; fixed_list: of an element.
   std::size_t size = 0;
   std::size_t custom = 0;  // custom_text: which of the transcoder's custom ids
   // option, lists: the inner type; record: its members; untagged: its
   // alternatives; custom_text: the shape of its wire type (fixed_shape).
   std::vector<Node> children;
   // record: `"name":` for the first member, `,"name":` for the others, and
   // the layout the codec splits the record by.
   std::vector<std::string> keys;
   std::vector<::psio::detail::pssz_field_layout> fields;
   std::vector<st::Enumerator> names;  // enumeration
   // deferred: the type, as written (null: the root, deferred whole).
   std::shared_ptr<const st::AnyType> type;
};

// A custom id the prepared type depends on, and what it was prepared as.
struct CustomUse
{
   std::string id;
   bool text = false;  // the handler's text; false: the inner type's
};

inline bool plain_int(const st::Int &type) noexcept
{
   return type.bits == 8 || type.bits == 16 || type.bits == 32 || type.bits == 64;
}
template <std::size_t N>
bool one_of(std::string_view name, const std::string_view (&names)[N]) noexcept
{
   for (const auto candidate : names)
      if (name == candidate)
         return true;
   return false;
}
// Attributes that neither the bytes nor the text depend on (pssz_ir.hpp
// `attributes`, and what the JSON writer reads: tuple, lengthBound, jsonInt,
// ijsonInt).
inline bool inert(const std::vector<st::Attribute> &attributes, bool record, bool member)
{
   static constexpr std::string_view any[] = {"doc", "description", "visible"};
   static constexpr std::string_view of_member[] = {"field", "default", "deprecated", "protobuf"};
   for (const auto &attribute : attributes)
   {
      if (one_of(attribute.name, any))
         continue;
      if (record && !member && attribute.name == "definitionWillNotChange")
         continue;
      if (record && member && one_of(attribute.name, of_member))
         continue;
      return false;
   }
   return true;
}

// Whether no value of `type` nests deeper than max_static_depth. Every node
// of the IR counts as a level, which is at least what the codec counts.
// False also for a recursive type, a name the schema does not have, and a
// type too large to walk.
class Depth
{
   const st::Schema &schema;
   std::vector<std::string_view> active;
   std::size_t steps = 0;

   bool box(const st::Box<st::AnyType> &type, std::size_t depth)
   {
      return type.get() && shallow(*type, depth + 1);
   }
   bool members(const std::vector<st::Member> &all, std::size_t depth)
   {
      for (const auto &member : all)
         if (!box(member.type, depth))
            return false;
      return true;
   }

 public:
   explicit Depth(const st::Schema &schema) : schema(schema) {}

   bool shallow(const st::AnyType &type, std::size_t depth)
   {
      if (depth > max_static_depth || ++steps > max_nodes)
         return false;
      if (auto named = std::get_if<st::Type>(&type.value))
      {
         for (const auto name : active)
            if (name == named->type)
               return false;
         const st::AnyType *inner = schema.get(named->type);
         if (!inner)
            return false;
         active.push_back(named->type);
         const bool ok = shallow(*inner, depth);
         active.pop_back();
         return ok;
      }
      if (std::holds_alternative<st::Int>(type.value) ||
          std::holds_alternative<st::Float>(type.value))
         return true;
      if (auto t = std::get_if<st::Struct>(&type.value))
         return members(t->members, depth);
      if (auto t = std::get_if<st::Object>(&type.value))
         return members(t->members, depth);
      if (auto t = std::get_if<st::Variant>(&type.value))
         return members(t->members, depth);
      if (auto t = std::get_if<st::Tuple>(&type.value))
      {
         for (const auto &member : t->members)
            if (!box(member, depth))
               return false;
         return true;
      }
      if (auto t = std::get_if<st::Array>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::List>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::BoundedList>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::Option>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::Nested>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::Custom>(&type.value))
         return box(t->type, depth);
      if (auto t = std::get_if<st::Enum>(&type.value))
         return box(t->type, depth);
      return false;  // a resource
   }
};

// `"name":` as the JSON writer writes a member's key. False: a name that
// has no JSON text.
inline bool key_text(std::string_view name, std::string &out)
{
   ::psio::detail::json_impl::writer w{out, "json", false};
   ::psio::detail::json_impl::write_string(w, name, false);
   w.put(':');
   w.finish();
   return w.err.empty();
}

class Builder
{
   const st::Schema &schema;
   const CustomHandlers *handlers;
   const detail::Codec<0> codec;
   std::vector<CustomUse> &uses;
   std::size_t made = 0;

   Node defer(const st::AnyType &type)
   {
      Node out;
      if (!overflow)
         out.type = std::make_shared<const st::AnyType>(type);
      return out;
   }
   // The wire type under a text handler, when it is one whose bytes the
   // handler can be given as they are: the writer of pssz_to_json hands the
   // handler the decoded value encoded again, so every accepted encoding
   // must be the canonical one, and what is accepted must be decidable
   // without the value's text. Integers of 8 to 128 bits, bool, char, a
   // "hex" byte array, and fixed records of those: `out` is an integer (a
   // run of `size` bytes), a boolean, or a stable record of the same.
   bool fixed_shape(const st::AnyType &input, Node &out, std::size_t depth = 0)
   {
      const st::AnyType *type = input.resolve(schema);
      if (!type || depth > max_static_depth || ++made > max_nodes)
         return false;
      if (auto integer = std::get_if<st::Int>(&type->value))
      {
         out.what = kind::integer;
         out.size = integer->bits / 8;
         return plain_int(*integer) || integer->bits == 128;
      }
      if (auto custom = std::get_if<st::Custom>(&type->value))
      {
         out.size = 1;
         if (custom->id == "bool")
            out.what = kind::boolean;
         else if (custom->id == "char")
            out.what = kind::integer;
         else
         {
            if (custom->id != "hex" || !custom->type.get())
               return false;
            const st::AnyType *container = custom->type->resolve(schema);
            auto array = container ? std::get_if<st::Array>(&container->value) : nullptr;
            if (!array || array->len == 0 || array->len > 0xffff)
               return false;
            out.what = kind::integer;
            out.size = static_cast<std::size_t>(array->len);
         }
         return true;
      }
      const std::vector<st::Member> *members = nullptr;
      if (auto fields = std::get_if<st::Struct>(&type->value))
      {
         if (!inert(fields->attributes, true, false))
            return false;
         members = &fields->members;
      }
      else if (auto object = std::get_if<st::Object>(&type->value))
      {
         if (!inert(object->attributes, true, false) || !detail::dwnc(object->attributes))
            return false;
         members = &object->members;
      }
      else
         return false;
      out.what = kind::record;
      out.stable = true;
      out.size = 0;
      for (const auto &member : *members)
      {
         Node child;
         if (!inert(member.attributes, true, true) || !member.type.get() ||
             !fixed_shape(*member.type, child, depth + 1))
            return false;
         out.size += child.size;
         out.children.push_back(std::move(child));
      }
      return out.size != 0 && out.size <= 0xffff;
   }

   Node custom(const st::AnyType &input, const st::Custom &type)
   {
      Node out;
      if (type.id == "bool")
         out.what = kind::boolean;
      else if (type.id == "char")
      {
         out.what = kind::integer;
         out.size = 1;
      }
      else if (detail::text_adapter_id(type.id))
      {
         const st::AnyType *container = type.type.get() ? type.type->resolve(schema) : nullptr;
         if (!container || !std::holds_alternative<st::List>(container->value))
            return defer(input);
         out.what = kind::text;
         out.utf8 = type.id == "utf8";
      }
      else if (type.id == "hex")
      {
         const st::AnyType *container = type.type.get() ? type.type->resolve(schema) : nullptr;
         if (!container)
            return defer(input);
         if (auto array = std::get_if<st::Array>(&container->value))
         {
            if (array->len > 0xffff'ffffu)
               return defer(input);
            out.exact = true;
            out.size = static_cast<std::size_t>(array->len);
         }
         else if (!std::holds_alternative<st::List>(container->value))
            return defer(input);
         out.what = kind::bytes;
      }
      else if (detail::wire_custom_id(type.id) || type.id == "box" || type.id == "json" ||
               !type.type.get())
         return defer(input);
      else if (const auto time = ::psio::parse_time_schema_id(type.id))
      {
         // A presentation the codecs supply themselves over a tick integer:
         // a point is its RFC 3339 text, a duration its number.
         const st::AnyType *under = type.type->resolve(schema);
         auto ticks = under ? std::get_if<st::Int>(&under->value) : nullptr;
         if (!ticks || !plain_int(*ticks))
            return defer(input);
         out.what = kind::integer;
         out.size = ticks->bits / 8;
         out.is_signed = ticks->isSigned;
         if (time->point)
         {
            out.what = kind::time_point;
            out.digits = ::psio::time_fraction_digits(time->num, time->den);
            if (out.digits < 0)
               return defer(input);
         }
      }
      else if (::psio::reserved_time_schema_id(type.id))
         return defer(input);
      else if (!handlers)
         return node(*type.type);  // its wire type
      else
      {
         const auto *handler = handlers->find(type.id);
         if (!handler && handlers->require_all)
            return defer(input);
         if (handler && handler->to_json)
            return defer(input);
         if (!handler || !handler->to_text)
         {
            if (handler && handler->check)
               return defer(input);
            uses.push_back({type.id, false});
            return node(*type.type);
         }
         Node shape;
         if (!fixed_shape(*type.type, shape))
            return defer(input);
         out.what = kind::custom_text;
         out.size = shape.size;
         out.children.push_back(std::move(shape));
         out.custom = uses.size();
         uses.push_back({type.id, true});
      }
      return out;
   }

   Node record(const st::AnyType &input, const st::AnyType &type,
               const std::vector<st::Member> &members,
               const std::vector<st::Attribute> &attributes, bool stable)
   {
      if (!inert(attributes, true, false))
         return defer(input);
      for (const auto &member : members)
         if (!inert(member.attributes, true, true) || !member.type.get())
            return defer(input);
      std::size_t width = 0;
      if (!codec.width(type, width).ok())
         return defer(input);
      Node out;
      out.what = kind::record;
      out.stable = stable;
      out.width = static_cast<std::uint8_t>(width);
      for (const auto &member : members)
      {
         detail::Layout layout;
         if (!codec.layout_of(*member.type, layout).ok())
            return defer(input);
         std::string key = out.keys.empty() ? "" : ",";
         if (!key_text(member.name, key))
            return defer(input);
         Node child = node(*member.type);
         // An absent member is `null` because its type is an optional: one
         // that is not read as one here is left to the writer.
         if (layout.optional && child.what != kind::option)
            return defer(input);
         out.fields.push_back({layout.fixed ? layout.size : width, !layout.fixed, layout.optional});
         out.keys.push_back(std::move(key));
         out.children.push_back(std::move(child));
      }
      return out;
   }

 public:
   // More nodes than a type may be prepared into: the result is not used.
   bool overflow = false;

   Builder(const st::Schema &schema, const CustomHandlers *handlers, std::vector<CustomUse> &uses)
       : schema(schema), handlers(handlers), codec(schema), uses(uses)
   {
   }

   bool accepts(const st::AnyType &root) const { return codec.metadata(root).ok(); }

   Node node(const st::AnyType &input)
   {
      if (overflow || ++made > max_nodes)
      {
         overflow = true;
         return Node{};
      }
      const st::AnyType *type = input.resolve(schema);
      if (!type)
         return defer(input);
      Node out;
      if (auto integer = std::get_if<st::Int>(&type->value))
      {
         if (plain_int(*integer))
            out.what = kind::integer;
         else if (integer->bits == 128)
            out.what = kind::wide;
         else if (integer->bits == 256 && !integer->isSigned)
            out.what = kind::u256;
         else
            return defer(input);
         out.size = integer->bits / 8;
         out.is_signed = integer->isSigned;
      }
      else if (auto real = std::get_if<st::Float>(&type->value))
      {
         if (real->exp == 8 && (real->mantissa == 23 || real->mantissa == 24))
            out.size = 4;
         else if (real->exp == 11 && (real->mantissa == 52 || real->mantissa == 53))
            out.size = 8;
         else
            return defer(input);
         out.what = kind::floating;
      }
      else if (auto named = std::get_if<st::Enum>(&type->value))
      {
         const st::AnyType *under = named->type.get() ? named->type->resolve(schema) : nullptr;
         auto integer = under ? std::get_if<st::Int>(&under->value) : nullptr;
         if (!integer || !plain_int(*integer))
            return defer(input);
         out.what = kind::enumeration;
         out.size = integer->bits / 8;
         out.is_signed = integer->isSigned;
         out.names = named->members;
      }
      else if (auto adapter = std::get_if<st::Custom>(&type->value))
         return custom(input, *adapter);
      else if (auto option = std::get_if<st::Option>(&type->value))
      {
         bool selector = false;
         if (!option->type.get() || !codec.optional_selector(*option->type, selector).ok())
            return defer(input);
         out.what = kind::option;
         out.selector = selector;
         out.children.push_back(node(*option->type));
      }
      else if (auto list = std::get_if<st::List>(&type->value))
      {
         detail::Layout layout;
         if (!list->type.get() || !codec.layout_of(*list->type, layout).ok())
            return defer(input);
         if (layout.fixed)
         {
            out.what = kind::fixed_list;
            out.size = layout.size;
         }
         else
         {
            std::size_t width = 0;
            if (!codec.width(*type, width).ok())
               return defer(input);
            out.what = kind::list;
            out.width = static_cast<std::uint8_t>(width);
         }
         out.children.push_back(node(*list->type));
      }
      else if (auto variant = std::get_if<st::Variant>(&type->value))
      {
         if (!detail::find_attribute(variant->attributes, "untagged") ||
             variant->members.empty() || variant->members.size() > 256)
            return defer(input);
         for (const auto &attribute : variant->attributes)
            if (attribute.name != "untagged" && !inert({attribute}, false, false))
               return defer(input);
         for (const auto &member : variant->members)
            if (!inert(member.attributes, false, true) || !member.type.get())
               return defer(input);
         out.what = kind::untagged;
         for (const auto &member : variant->members)
            out.children.push_back(node(*member.type));
      }
      else if (auto fields = std::get_if<st::Struct>(&type->value))
         return record(input, *type, fields->members, fields->attributes, true);
      else if (auto object = std::get_if<st::Object>(&type->value))
         return record(input, *type, object->members, object->attributes,
                       detail::dwnc(object->attributes));
      else
         return defer(input);
      return out;
   }
};

// The most record fields on one path from `node` down: the room a walk
// needs for the fields' spans.
inline std::size_t span_room(const Node &node)
{
   if (node.what == kind::custom_text)
      return 0;
   std::size_t below = 0;
   for (const auto &child : node.children)
      below = std::max(below, span_room(child));
   return below + (node.what == kind::record ? node.children.size() : 0);
}
inline void count(const Node &node, std::size_t &direct, std::size_t &deferred)
{
   ++(node.what == kind::deferred ? deferred : direct);
   if (node.what == kind::custom_text)
      return;
   for (const auto &child : node.children)
      count(child, direct, deferred);
}

inline std::uint64_t load(const char *p, std::size_t size) noexcept
{
   if (std::endian::native == std::endian::little)
   {
      switch (size)
      {
      case 1:
         return static_cast<unsigned char>(*p);
      case 2:
      {
         std::uint16_t v;
         std::memcpy(&v, p, 2);
         return v;
      }
      case 4:
      {
         std::uint32_t v;
         std::memcpy(&v, p, 4);
         return v;
      }
      case 8:
      {
         std::uint64_t v;
         std::memcpy(&v, p, 8);
         return v;
      }
      default:
         break;
      }
   }
   std::uint64_t v = 0;
   for (std::size_t i = 0; i < size && i < 8; ++i)
      v |= std::uint64_t{static_cast<unsigned char>(p[i])} << (8 * i);
   return v;
}
} // namespace transcode_detail

class JsonTranscoder
{
   using Node = transcode_detail::Node;
   using kind = transcode_detail::kind;
   using writer = ::psio::detail::json_impl::writer;
   using field_span = ::psio::detail::pssz_field_span;

   const schema_types::Schema *schema_;
   const CustomHandlers *handlers_;
   bool strict_ = false;
   // The root type, for a value that is given to pssz_to_json whole.
   std::shared_ptr<const schema_types::AnyType> type_;
   Node root_;
   std::vector<transcode_detail::CustomUse> uses_;
   std::size_t span_room_ = 0;
   std::size_t direct_ = 0, deferred_ = 0;

   struct Walk
   {
      writer &w;
      const bool ijson;
      field_span *spans;                              // room for the records on the way
      const CustomHandlers::Handler *const *handler;  // by Node::custom
      bool unknown = false;
      codec_status status{};
      // What the nodes given to pssz_to_json may still do between them: one
      // budget for the value (read_limits).
      read_limits *limits = nullptr;
   };
   static bool fail(Walk &walk, const char *what)
   {
      walk.status = detail::fail(what);
      return false;
   }
   // After text was written: whether the writer took it.
   static bool written(Walk &walk)
   {
      if (walk.w.err.empty()) [[likely]]
         return true;
      walk.status = walk.w.has_invariant
                        ? codec_status{walk.w.invariant}
                        : codec_fail(walk.w.err, 0, walk.ijson ? "ijson" : "json");
      return false;
   }

   template <typename Tag>
   codec_status existing_as(Tag tag, const schema_types::AnyType &type, std::span<const char> bytes,
                         std::string &out, bool *has_unknown, read_limits *limits) const
   {
      return pssz_to_json(*schema_, type, tag, bytes, out, has_unknown, handlers_, nullptr, limits);
   }
   codec_status existing(bool ijson, const schema_types::AnyType &type,
                         std::span<const char> bytes, std::string &out, bool *has_unknown,
                         read_limits *limits = nullptr) const
   {
      return ijson ? existing_as(::psio::ijson{}, type, bytes, out, has_unknown, limits)
                   : existing_as(::psio::json{}, type, bytes, out, has_unknown, limits);
   }

   // The registry's handlers of the ids in use, when each is still what the
   // type was prepared for.
   bool bind(const CustomHandlers::Handler **out) const
   {
      if (uses_.empty())
         return true;
      if (!handlers_ || handlers_->require_all != strict_)
         return false;
      for (std::size_t i = 0; i < uses_.size(); ++i)
      {
         const auto *handler = handlers_->find(uses_[i].id);
         if (uses_[i].text ? !handler || !handler->to_text || handler->to_json
                           : handler && (handler->to_text || handler->to_json || handler->check))
            return false;
         out[i] = handler;
      }
      return true;
   }

   static void integer(Walk &walk, std::size_t size, bool is_signed, std::uint64_t raw)
   {
      bool negative = false;
      std::uint64_t magnitude = raw;
      if (is_signed)
      {
         const unsigned unused = static_cast<unsigned>(64 - 8 * size);
         const auto value = static_cast<std::int64_t>(raw << unused) >> unused;
         negative = value < 0;
         magnitude = negative ? std::uint64_t{0} - static_cast<std::uint64_t>(value)
                              : static_cast<std::uint64_t>(value);
      }
      // 64 bits: a string beyond 2^53 - 1 under ijson.
      const bool quoted = walk.ijson && size == 8 && magnitude > json_detail::safe_integer;
      char buffer[32];
      char *p = buffer;
      if (quoted)
         *p++ = '"';
      if (negative)
         *p++ = '-';
      p = std::to_chars(p, buffer + sizeof(buffer) - 1, magnitude).ptr;
      if (quoted)
         *p++ = '"';
      walk.w.append(buffer, p);
   }
   // The value of `size` little-endian bytes (8, 16, 32 or 64 bits).
   static __int128 value_of(std::size_t size, bool is_signed, std::uint64_t raw) noexcept
   {
      if (!is_signed)
         return static_cast<__int128>(raw);
      const unsigned unused = static_cast<unsigned>(64 - 8 * size);
      return static_cast<std::int64_t>(raw << unused) >> unused;
   }
   // 128 bits: always a string under ijson, a bare number under json.
   static void wide(Walk &walk, bool is_signed, const char *p)
   {
      const unsigned __int128 raw =
          static_cast<unsigned __int128>(transcode_detail::load(p, 8)) |
          (static_cast<unsigned __int128>(transcode_detail::load(p + 8, 8)) << 64);
      const bool negative = is_signed && (raw >> 127);
      const unsigned __int128 magnitude = negative ? static_cast<unsigned __int128>(0) - raw : raw;
      char buffer[48];
      char *out = buffer;
      if (walk.ijson)
         *out++ = '"';
      if (negative)
         *out++ = '-';
      out = std::to_chars(out, buffer + sizeof(buffer) - 1, magnitude).ptr;
      if (walk.ijson)
         *out++ = '"';
      walk.w.append(buffer, out);
   }
   template <typename F> static bool floating(Walk &walk, F value)
   {
      if (!std::isfinite(value))
         return fail(walk, walk.ijson ? "ijson: non-finite float has no JSON text"
                                      : "json: non-finite float has no JSON text");
      char buffer[64];
      auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
      walk.w.append(buffer, result.ptr);
      return true;
   }
   // Whether `size` bytes are a value of a fixed shape (Builder::fixed_shape):
   // what the codec's decode accepts of it.
   static bool fixed_value(const Node &shape, const char *p, std::size_t size) noexcept
   {
      if (size != shape.size)
         return false;
      if (shape.what == kind::boolean)
         return p[0] == 0 || p[0] == 1;
      for (const Node &child : shape.children)
      {
         if (!fixed_value(child, p, child.size))
            return false;
         p += child.size;
      }
      return true;
   }
   static std::size_t offset(const char *p, std::size_t width) noexcept
   {
      std::size_t out = 0;
      for (std::size_t i = 0; i < width; ++i)
         out |= std::size_t{static_cast<unsigned char>(p[i])} << (8 * i);
      return out;
   }

   bool write(const Node &node, const char *p, std::size_t size, Walk &walk) const
   {
      switch (node.what)
      {
      case kind::integer:
         if (size != node.size)
            return fail(walk, "pssz IR: integer span mismatch");
         integer(walk, size, node.is_signed, transcode_detail::load(p, size));
         return true;
      case kind::wide:
         if (size != 16)
            return fail(walk, "pssz IR: integer span mismatch");
         wide(walk, node.is_signed, p);
         return true;
      case kind::u256:
      {
         if (size != 32)
            return fail(walk, "pssz IR: integer span mismatch");
         ::psio::uint256 value{};
         for (int i = 0; i < 4; ++i)
            value.limb[i] = transcode_detail::load(p + 8 * i, 8);
         std::string digits;
         if (walk.ijson)
            digits.push_back('"');
         ::psio::ext_int_detail::append_decimal_u256(digits, value);
         if (walk.ijson)
            digits.push_back('"');
         walk.w.append(std::string_view{digits});
         return true;
      }
      case kind::time_point:
      {
         if (size != node.size)
            return fail(walk, "pssz IR: integer span mismatch");
         char buffer[::psio::max_time_text_size + 2];
         buffer[0] = '"';
         char *end = ::psio::write_time_text(
             value_of(size, node.is_signed, transcode_detail::load(p, size)), node.digits,
             buffer + 1);
         if (!end)
            return fail(walk, "json: time point outside years 0000..9999 has no text");
         *end++ = '"';
         walk.w.append(buffer, end);
         return true;
      }
      case kind::bytes:
         if (node.exact && size != node.size)
            return fail(walk, "pssz IR: byte array count mismatch");
         if (walk.ijson)
         {
            ::psio::detail::json_impl::write_hex(
                walk.w, reinterpret_cast<const unsigned char *>(p), size);
            return true;
         }
         walk.w.put('[');
         for (std::size_t i = 0; i < size; ++i)
         {
            if (i)
               walk.w.put(',');
            char digits[4];
            walk.w.append(digits, std::to_chars(digits, digits + sizeof(digits),
                                                static_cast<unsigned char>(p[i]))
                                      .ptr);
         }
         walk.w.put(']');
         return true;
      case kind::floating:
         if (size != node.size)
            return fail(walk, "pssz IR: float span mismatch");
         if (size == 4)
            return floating(walk, std::bit_cast<float>(static_cast<std::uint32_t>(
                                     transcode_detail::load(p, 4))));
         return floating(walk, std::bit_cast<double>(transcode_detail::load(p, 8)));
      case kind::boolean:
         if (size != 1 || (p[0] != 0 && p[0] != 1))
            return fail(walk, "pssz IR: invalid bool");
         walk.w.append(p[0] ? std::string_view{"true"} : std::string_view{"false"});
         return true;
      case kind::enumeration:
      {
         if (size != node.size)
            return fail(walk, "pssz IR: integer span mismatch");
         std::uint64_t raw = transcode_detail::load(p, size);
         // The value as 64 bits, sign-extended: what a member's value is.
         std::uint64_t bits = raw;
         if (node.is_signed && size < 8 && (raw >> (8 * size - 1)) & 1)
            bits |= ~std::uint64_t{0} << (8 * size);
         // A listed value is its (first) name; any other its number.
         for (const auto &member : node.names)
            if (member.value == bits)
            {
               ::psio::detail::json_impl::write_string(walk.w, member.name, walk.ijson);
               return written(walk);
            }
         integer(walk, size, node.is_signed, raw);
         return true;
      }
      case kind::text:
         if (node.utf8)
            if (auto status = ::psio::utf8_spec::validate(std::span<const char>{p, size});
                !status.ok())
            {
               walk.status = std::move(status);
               return false;
            }
         ::psio::detail::json_impl::write_string(walk.w, std::string_view{p, size}, walk.ijson);
         return written(walk);
      case kind::custom_text:
      {
         if (!fixed_value(node.children[0], p, size))
            return fail(walk, "pssz IR: a custom value that is not a value of its wire type");
         const auto &handler = *walk.handler[node.custom];
         const std::span<const char> bytes{p, size};
         if (handler.check)
            if (auto status = handler.check(bytes); !status.ok())
            {
               walk.status = std::move(status);
               return false;
            }
         std::string text;
         if (!handler.to_text(bytes, text).ok())
            return fail(walk, "json: custom handler has no text for the value");
         ::psio::detail::json_impl::write_string(walk.w, text, walk.ijson);
         return written(walk);
      }
      case kind::option:
         if (node.selector)
         {
            if (size == 0)
               return fail(walk, "pssz IR: optional selector missing");
            if (p[0] == 0)
            {
               if (size != 1)
                  return fail(walk, "pssz IR: trailing None bytes");
               walk.w.append(std::string_view{"null"});
               return true;
            }
            if (p[0] != 1)
               return fail(walk, "pssz IR: invalid optional selector");
            return write(node.children[0], p + 1, size - 1, walk);
         }
         if (size == 0)
         {
            walk.w.append(std::string_view{"null"});
            return true;
         }
         return write(node.children[0], p, size, walk);
      case kind::fixed_list:
      {
         walk.w.put('[');
         if (size)
         {
            if (!node.size || size % node.size)
               return fail(walk, "pssz IR: fixed list span mismatch");
            const Node &element = node.children[0];
            for (std::size_t at = 0; at < size; at += node.size)
            {
               if (at)
                  walk.w.put(',');
               if (!write(element, p + at, node.size, walk))
                  return false;
            }
         }
         walk.w.put(']');
         return true;
      }
      case kind::list:
      {
         walk.w.put('[');
         if (size)
         {
            const std::size_t width = node.width;
            if (size < width)
               return fail(walk, "pssz IR: offset underrun");
            const std::size_t table = offset(p, width);
            if (!table || table % width || table > size)
               return fail(walk, "pssz IR: invalid list offset table");
            const std::size_t count = table / width;
            const Node &element = node.children[0];
            std::size_t begin = table;
            for (std::size_t i = 0; i < count; ++i)
            {
               // (slot i + 1 lies inside the table, which lies inside the bytes)
               const std::size_t end = i + 1 < count ? offset(p + (i + 1) * width, width) : size;
               if (begin > end || end > size)
                  return fail(walk, "pssz IR: invalid list offsets");
               if (i)
                  walk.w.put(',');
               if (!write(element, p + begin, end - begin, walk))
                  return false;
               begin = end;
            }
         }
         walk.w.put(']');
         return true;
      }
      case kind::record:
      {
         const std::size_t count = node.children.size();
         field_span *const spans = walk.spans;
         const std::span<const char> bytes{p, size};
         const std::span<const ::psio::detail::pssz_field_layout> fields{node.fields};
         const std::span<field_span> found{spans, count};
         bool unknown = false;
         auto status = node.width == 1
                           ? ::psio::detail::pssz_record_spans<1>(bytes, 0, size, node.stable,
                                                                  fields, found, unknown)
                       : node.width == 2
                           ? ::psio::detail::pssz_record_spans<2>(bytes, 0, size, node.stable,
                                                                  fields, found, unknown)
                           : ::psio::detail::pssz_record_spans<4>(bytes, 0, size, node.stable,
                                                                  fields, found, unknown);
         if (!status.ok())
         {
            walk.status = std::move(status);
            return false;
         }
         walk.unknown |= unknown;
         walk.spans = spans + count;
         walk.w.put('{');
         for (std::size_t i = 0; i < count; ++i)
         {
            walk.w.append(std::string_view{node.keys[i]});
            if (!spans[i].present)
            {
               // A pruned trailing optional.
               walk.w.append(std::string_view{"null"});
               continue;
            }
            const Node &child = node.children[i];
            const char *at = p + spans[i].begin;
            const std::size_t length = spans[i].end - spans[i].begin;
            if (!write(child, at, length, walk))
               return false;
            // Pruning is mandatory: the last slot written is never an
            // absent optional (pssz_ir.hpp unpruned_tail).
            if (!node.stable && !unknown && node.fields[i].optional &&
                !(i + 1 < count && spans[i + 1].present) &&
                (child.selector ? at[0] == 0 : length == 0))
               return fail(walk, "pssz IR: trailing absent optional field was not pruned");
         }
         walk.w.put('}');
         walk.spans = spans;
         return true;
      }
      case kind::untagged:
         if (size == 0)
            return fail(walk, "pssz IR: variant selector missing or invalid schema");
         if (static_cast<unsigned char>(p[0]) >= node.children.size())
            return fail(walk, "pssz IR: variant selector out of range");
         return write(node.children[static_cast<unsigned char>(p[0])], p + 1, size - 1, walk);
      case kind::deferred:
      {
         std::string text;
         bool unknown = false;
         auto status =
             existing(walk.ijson, *node.type, std::span<const char>{p, size}, text, &unknown,
                      walk.limits);
         if (!status.ok())
         {
            walk.status = std::move(status);
            return false;
         }
         walk.unknown |= unknown;
         walk.w.append(std::string_view{text});
         return true;
      }
      }
      return fail(walk, "pssz IR: unsupported schema type");
   }

 public:
   // Reads `root` once. `handlers` are those pssz_to_json would be given.
   // Never fails: a type that cannot be read directly is deferred, and a
   // type the codec refuses is refused when a value is transcoded.
   JsonTranscoder(const schema_types::Schema &schema, const schema_types::AnyType &root,
                  const CustomHandlers *handlers = nullptr)
       : schema_(&schema), handlers_(handlers), strict_(handlers && handlers->require_all),
         type_(std::make_shared<const schema_types::AnyType>(root))
   {
      transcode_detail::Builder builder(schema, handlers, uses_);
      if (builder.accepts(root) && transcode_detail::Depth(schema).shallow(root, 0))
      {
         root_ = builder.node(root);
         if (builder.overflow)
            root_ = Node{};
      }
      if (root_.what == kind::deferred)
      {
         // Deferred whole: nothing of the registry is depended on.
         root_ = Node{};
         uses_.clear();
      }
      span_room_ = transcode_detail::span_room(root_);
      transcode_detail::count(root_, direct_, deferred_);
   }

   // How many nodes of the type are written directly, and how many are
   // given to pssz_to_json.
   std::pair<std::size_t, std::size_t> nodes() const noexcept { return {direct_, deferred_}; }
   // Whether the whole type is given to pssz_to_json.
   bool whole_deferred() const noexcept { return root_.what == kind::deferred; }
   // Whether the registry still has the ids in use as the type was prepared
   // for them (see the header); when not, every value goes to pssz_to_json.
   bool current() const
   {
      if (uses_.empty())
         return true;
      std::vector<const CustomHandlers::Handler *> bound(uses_.size());
      return bind(bound.data());
   }

   // Appends the JSON (`ijson` false) or I-JSON text of the `root` value
   // `bytes` to `out`, which is unchanged on failure. `has_unknown`, on
   // success: whether unknown appended optional fields were dropped.
   // `limits`: what the read may do (read_limits), counted down here; null
   // for the defaults.
   [[nodiscard]] codec_status transcode(bool ijson, std::span<const char> bytes, std::string &out,
                                        bool *has_unknown = nullptr, read_limits *limits = nullptr) const
   {
      read_limits defaults{};
      if (!limits)
         limits = &defaults;
      static constexpr std::size_t inline_spans = 64, inline_handlers = 8;
      const CustomHandlers::Handler *few[inline_handlers];
      std::vector<const CustomHandlers::Handler *> many;
      const CustomHandlers::Handler **bound = few;
      if (uses_.size() > inline_handlers)
      {
         many.resize(uses_.size());
         bound = many.data();
      }
      if (root_.what == kind::deferred || !bind(bound))
         return existing(ijson, *type_, bytes, out, has_unknown, limits);

      field_span local[inline_spans];
      std::unique_ptr<field_span[]> heap;
      field_span *spans = local;
      if (span_room_ > inline_spans)
      {
         heap.reset(new field_span[span_room_]);
         spans = heap.get();
      }
      const std::size_t start = out.size();
      writer w{out, ijson ? "ijson" : "json", false};
      Walk walk{w, ijson, spans, bound};
      walk.limits = limits;
      const bool ok = write(root_, bytes.data(), bytes.size(), walk) && written(walk);
      w.finish();
      if (!ok)
      {
         out.resize(start);
         return std::move(walk.status);
      }
      if (has_unknown)
         *has_unknown = walk.unknown;
      return codec_ok();
   }
   template <::psio::detail::json_impl::json_family Fmt>
   [[nodiscard]] codec_status transcode(Fmt, std::span<const char> bytes, std::string &out,
                                        bool *has_unknown = nullptr, read_limits *limits = nullptr) const
   {
      return transcode(Fmt::i_json, bytes, out, has_unknown, limits);
   }
};
} // namespace psio::pssz_ir
