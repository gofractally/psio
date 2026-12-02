#pragma once
//
// psio/graphql/pql.hpp — a compiled query run against C++ values, the PSSZ
// response written directly.
//
//    using api = psio::graphql::pql::service<Query>;            // or <Query, Mutation>
//    std::vector<char> reply = api::answer(root, request_body); // POST /pql
//    std::vector<char> bytes = api::schema_bytes();             // GET  /pql-schema
//
// pql is a GraphQL query with its names resolved: each field is the *slot*
// of its resolver in the object type's handler table (the numbering
// `psio::graphql` already has: members, then methods, a flattened member's
// slots in place), followed by its arguments as PSSZ values and its
// selection set. A service that answers pql parses no text and writes no
// JSON. A client compiles text to pql against the schema the service
// publishes (pql_schema.hpp) and turns the PSSZ answer into JSON.
//
// This is the same protocol as the Rust library's (rust/psio/src/graphql):
// the same units, the same request and answer bytes, the same published
// schema. A client in either language queries a service in the other.
//
// Two passes over a query:
//
//   scan   checks every unit (the slot exists and is visible, a selection
//          set exactly where the field is an object or a union, arguments
//          well formed), folds the signatures of the fields the query uses,
//          and computes each selection set's PSSZ width and fixed-region
//          size (docs/pssz-spec.md 3.2, `fit`);
//   emit   calls the resolvers and appends bytes.
//
// The response is the PSSZ value of the type the query selects: each
// selection set an extensible record whose members are the selected fields
// in query order; an optional, a pointer or a `result` an Optional; a range
// a List; a `std::variant` an untagged Variant; a leaf by its own PSSZ.
//
// ## Units (little-endian, 16 bits)
//
//   header 8 bytes: 'p' 1 op P, unit count: u16, heap bytes: u16
//                   (op 0: query, 1: mutation; P: how many parameters)
//   field unit      slot: 12 bits | SET 0x1000 | ARGS 0x2000; slot 0xFFF: __typename
//     if SET        + 1 unit: the units of the selection below
//     if ARGS       + 1 unit per argument: last:1 param:5 src:2 small:8
//                     src 0: the value is `small`   src 1: + 1 unit, a heap offset   src 2: null
//                     src 3: the value of parameter `small`
//   under a union   per member selected, ascending: ON 0x4000 | member index, 1 unit (length), the set
//   parameters      after the units, when P > 0: 2 units per parameter, flags
//                   (1: declared non-null, 2: has a default) and the heap
//                   offset of the default (0 without one)
//   heap            an argument value is the PSSZ of its type: as is when the
//                   type has a fixed size, else after a u16 byte count
//   values          after the heap, in a request for a query with parameters:
//                   count: u16 (= P), one u16 per parameter, the values.
//                   0: no value is given, 1: null, else the offset from the
//                   start of `values` of the value, written as in the heap
//
// A query without parameters (P = 0) is what it was before there were any:
// docs/pql.md has the whole of it.
//
// ## Request and answer
//
//   request   signature: u64, then the query, then the values of its parameters
//   answer    0, data length: u32, data (PSSZ), the PSSZ of the field errors
//             (no data bytes: `data` is null — a field that cannot be null failed
//             with nothing nullable above it)
//             1, the reason the query was refused (UTF-8)
//             2  the query was compiled for other definitions of its fields
//
// A query's signature is the fold of the signatures of the fields it uses
// (each a constant: a hash of the field's name, type and arguments, and of
// the wire facts of its leaf type). The service folds its own while it scans
// and runs nothing when the two differ.
//
// A tuple (a pair, an entry of a map) of several types is the object
// `Tuple_<A>_<B>` with the fields `_0`, `_1`, …, as in the text engine; a
// tuple of one type is a list of its elements.
//
// ## Stored rows
//
// A resolver that has a row as its PSSZ bytes (a table row) returns the
// bytes — `psio::graphql::stored<Row>`, or an optional, a range or a
// connection of them — instead of a decoded `Row`:
//
//    std::optional<psio::graphql::stored<Row>> row(std::uint64_t id) const
//    {
//       auto bytes = table.get(id);                 // std::span<const char>
//       if (!bytes) return std::nullopt;
//       return psio::graphql::stored<Row>{*bytes};
//    }
//
// (A `psio::pssz_view<Row>`, a trusted view or a `psio::buffer<Row>` is
// answered from in the same way. A view of a record compares the record's
// header where the resolver constructs it, and fails there on bytes that
// are not a frame; `stored` leaves all of it to the query.)
//
// The schema, the signatures, the slots and the answers are those of the
// same resolver returning `Row`. The row is not decoded: each selected
// field is placed in the row's bytes (every offset is compared with the
// bytes it is read from) and copied to the answer; and where a selection
// set is the whole record — every field of the type, in declaration order
// — the record's bytes are the answer's, and are copied as they are (see
// `stored_width`). A method of the row's type is the one thing that needs
// the object: the row is validated and decoded for it.
//
// Bytes that are not a value of the row's type are not trusted: the query
// is refused ("a stored row is not a value of its type"), as the Rust
// library does. This holds, without exceptions, for rows made of leaves,
// std::optional, std::vector and reflected records in the automatic
// profile; a member of another kind (a tuple, a variant, a map, an array, a
// psio::nested, a member under a width-narrowing annotation) is read
// through its psio::view, which reports a member it cannot place with
// psio::codec_abort — a psio::codec_exception, caught here, in a build with
// PSIO_EXCEPTIONS_ENABLED; the abort handler otherwise.

#include <psio/graphql.hpp>
#include <psio/graphql/pql_schema.hpp>
#include <psio/pssz.hpp>
#include <psio/pssz_view.hpp>
#include <psio/schema_builder.hpp>

#include <bit>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace psio::graphql::pql::detail
{
   // The encoding of an M at a position of format Fmt, as a source: the
   // bytes of a row (what a resolver returns), or of a member, an element
   // or a payload placed in one.
   using ::psio::graphql::stored;
   // A reflected record's bytes with every member placed.
   template <typename M>
   struct placed;
}  // namespace psio::graphql::pql::detail

namespace psio::graphql::detail
{
   template <typename M>
   struct logical<::psio::graphql::pql::detail::placed<M>>
   {
      using type = M;
   };
}  // namespace psio::graphql::detail

namespace psio::graphql::pql
{
#if defined(PSIO_PQL_COUNT_SPLICES)
   // For tests: how many records were answered by copying the stored row.
   inline std::size_t spliced_records = 0;
#endif

   inline constexpr std::uint16_t SET = 0x1000, ARGS = 0x2000, ON = 0x4000, TYPENAME = 0x0FFF;
   inline constexpr std::uint32_t INDEX     = 0x8000'0000;  // a list index in an error path
   inline constexpr int           max_depth = 32;
   // The source of an argument whose value is a parameter's.
   inline constexpr unsigned      PARAMETER = 3;
   // In a parameter's flags: it was declared non-null (`$id: Int!`); it has
   // a default, in the heap.
   inline constexpr std::uint16_t PARAM_REQUIRED = 1, PARAM_DEFAULT = 2;
   // The most bytes the parameter values of a request may take: they are
   // addressed by 16-bit offsets, as the heap is.
   inline constexpr std::size_t   max_value_bytes = 0xFFFF;

   inline constexpr std::uint64_t signature_start    = 0xcbf2'9ce4'8422'2325ull;
   inline constexpr std::uint64_t typename_signature = 0x5f5f'7479'7065'6e61ull;
   constexpr std::uint64_t member_signature(std::size_t index) noexcept { return 0x6f6e'0000'0000'0000ull | index; }
   constexpr std::uint64_t fold(std::uint64_t state, std::uint64_t signature) noexcept
   {
      return std::rotl((state ^ signature) * 0x0000'0100'0000'01b3ull, 23);
   }

   struct limits
   {
      std::size_t max_response_bytes = std::size_t{8} << 20;
      std::size_t max_units          = 8192;
      // Off unless set: the most a query may cost, estimated before anything
      // runs. A field costs 1 (or its `cost`), plus what is selected beneath
      // it, times its page size when it is a list: the value of its `first`
      // / `last` argument, else default_list_size. A page size given to a
      // field that is not a list (a connection) is the size of the first
      // list beneath it. A host that already bounds what a query may do (a
      // wasm execution limit, a timeout) has no need of it.
      std::optional<std::uint64_t> max_complexity;
      std::uint32_t                default_list_size = 10;
   };

   // A field that failed: it is null in the response. `path`: from the root,
   // the unit index of each field, INDEX | i for element i of a list.
   struct field_error
   {
      std::string                message;
      std::vector<std::uint32_t> path;
      friend bool operator==(const field_error&, const field_error&) = default;
   };
   PSIO_REFLECT(field_error, message, path)

   namespace detail
   {
      namespace gd = ::psio::graphql::detail;
      namespace pz = ::psio::detail::pssz_impl;

      struct set_info
      {
         std::uint8_t  w     = 0;
         std::uint32_t fixed = 0;
         // The set selects every field of its type, in order, at the width
         // the type is stored with: a stored record's bytes are the answer's.
         bool          identity = false;
      };

      struct context : ::psio::graphql::context
      {
         const std::uint8_t*        units   = nullptr;
         std::uint32_t              n_units = 0;
         // The heap, then (for a query with parameters) the request's values.
         const std::uint8_t*        heap    = nullptr;
         std::uint32_t              n_heap  = 0;
         std::uint32_t              n_values = 0;  // the bytes of the values
         // The parameter table: 4 bytes per parameter.
         const std::uint8_t*        params   = nullptr;
         std::uint32_t              n_params = 0;
         std::uint8_t               operation = 0;
         limits                     lim;
         std::vector<set_info>      info;       // by the unit index of a set's first unit
         std::vector<std::uint32_t> slots;      // offset-slot positions of the records being written
         std::vector<std::uint32_t> offsets;    // element offsets of the lists being written
         std::vector<std::uint32_t> path;
         std::vector<field_error>   errors;
         std::uint64_t              signature = signature_start;
         // A field failed where no null can go: the failure rises to the
         // nearest nullable position, which becomes null (GraphQL's rule;
         // the text engine does the same).
         bool                       bubbling  = false;
         // Scan, when a cost limit is set: the cost of what was scanned so
         // far at this level, and the page size a field above gave for the
         // next list.
         std::uint64_t                cost = 0;
         std::optional<std::uint32_t> page;
         // Whether the optional just written was written as absent.
         bool                       absent    = false;
         bool                       root_null = false;
         // Scan: whether what was just scanned selects all of a stored value.
         bool                       identity  = false;
         // A stored row is being looked at, not written: a value without a
         // text is not an error yet.
         bool                       quiet     = false;
         std::vector<char>          scratch;
         const char*                invalid   = nullptr;
         // Scan: why the first argument that is not a value of its type is
         // not one. The request is refused for it once the scan is done
         // (a query for other field definitions is that first), and before
         // any field is run.
         const char*                bad_argument = nullptr;
         std::vector<char>*         out       = nullptr;

         std::uint16_t unit(std::uint32_t i) const noexcept
         {
            return static_cast<std::uint16_t>(units[2 * i] | (units[2 * i + 1] << 8));
         }
         bool fail(const char* why) noexcept
         {
            invalid = why;
            return false;
         }
         // `len` bytes of an argument value at `at`: inside the heap, or
         // inside the request's parameter values, and never across the two.
         const std::uint8_t* value_bytes(std::size_t at, std::size_t len) const noexcept
         {
            const std::size_t end = at + len;  // both are below 2^32
            if (end <= n_heap || (at >= std::size_t{n_heap} + 2 && end <= std::size_t{n_heap} + n_values))
               return heap + at;
            return nullptr;
         }
         void field_failed(std::string_view message) { errors.push_back({std::string{message}, path}); }
         bool rise(std::string_view message)
         {
            if (quiet)
               return false;
            field_failed(message);
            bubbling = true;
            return false;
         }
      };

      inline constexpr const char* no_field     = "no such field";
      inline constexpr const char* too_deep     = "selection sets nested too deeply";
      inline constexpr const char* too_large    = "the response is larger than this service allows";
      inline constexpr const char* other_fields = "the query was compiled for other definitions of the fields it uses";
      inline constexpr const char* too_costly = "the query costs more than this service allows";
      // A field's arguments are given in ascending index, each at most once.
      inline constexpr const char* argument_order = "arguments out of order or given twice";
      // An argument value (an input object, at any depth) with members
      // after the ones its type has.
      inline constexpr const char* unknown_members = "an argument value with fields its type does not have";
      inline constexpr const char* not_valid       = "an argument value that is not valid";
      // A stored row that is not what its type says.
      inline constexpr const char* stored_row = "a stored row is not a value of its type";

      // An argument that gives a field's page size, and how its value is
      // read: an integer of `bytes` bytes (0: not an integer, no page).
      struct page_int
      {
         std::uint8_t bytes     = 0;
         bool         is_signed = false;
      };
      struct field_cost
      {
         std::uint32_t cost  = 1;
         std::int8_t   first = -1, last = -1;  // the arguments named `first` / `last`
         page_int      first_int{}, last_int{};
      };

      // ── What a source type is on the wire ───────────────────────────
      template <typename S>
      using logical = gd::logical_t<std::remove_cvref_t<S>>;
      template <typename S>
      inline constexpr gd::shape shape_v = gd::shape_of<logical<S>>();

      // The type whose PSSZ a leaf is written as.
      template <typename L>
      struct leaf_wire
      {
         using type = L;
      };
      template <>
      struct leaf_wire<std::string_view>
      {
         using type = std::string;
      };
      template <>
      struct leaf_wire<::psio::graphql::page_cursor>
      {
         using type = std::string;  // the key as hex, as its text is
      };
      template <typename S>
      using wire_t = typename leaf_wire<logical<S>>::type;

      template <typename S>
      using nullable_inner_t = typename gd::nullable_inner<logical<S>>::type;
      template <typename S>
      using result_inner_t = std::remove_cvref_t<decltype(*std::declval<const logical<S>&>())>;
      template <typename S>
      using element_t = gd::element_source_t<logical<S>>;

      // Whether a field of this type is inline in its record's fixed region,
      // and its size there.
      template <typename S>
      constexpr bool is_fixed() noexcept
      {
         if constexpr (shape_v<S> == gd::shape::leaf)
            return pz::is_fixed_v<wire_t<S>>;
         else
            return false;
      }
      template <typename S>
      constexpr std::uint32_t fixed_size() noexcept
      {
         if constexpr (shape_v<S> == gd::shape::leaf && pz::is_fixed_v<wire_t<S>>)
            return static_cast<std::uint32_t>(pz::fixed_size_of<wire_t<S>>());
         else
            return 0;
      }
      // docs/pssz-spec.md 3.4: can the encoding be zero bytes? (Then an
      // optional of it has the selector byte.)
      template <typename S>
      constexpr bool can_be_empty() noexcept
      {
         switch (shape_v<S>)
         {
            case gd::shape::leaf: return pz::optional_uses_selector_v<wire_t<S>>;
            case gd::shape::nullable:
               if constexpr (shape_v<S> == gd::shape::nullable)
                  return !can_be_empty<nullable_inner_t<S>>();
               else
                  return false;
            case gd::shape::result:
               if constexpr (shape_v<S> == gd::shape::result)
                  return !can_be_empty<result_inner_t<S>>();
               else
                  return false;
            case gd::shape::list:
            case gd::shape::tuple_list: return true;
            default: return false;
         }
      }
      template <typename S>
      inline constexpr bool is_nullable_v = shape_v<S> == gd::shape::nullable || shape_v<S> == gd::shape::result;

      // The wire facts of a type, for a field's signature.
      template <typename S>
      constexpr std::uint64_t wire_signature() noexcept
      {
         switch (shape_v<S>)
         {
            case gd::shape::leaf:
               return fold(fold(0x77, is_fixed<S>() ? fixed_size<S>() + 1 : 0), can_be_empty<S>());
            case gd::shape::nullable:
               if constexpr (shape_v<S> == gd::shape::nullable)
                  return fold(wire_signature<nullable_inner_t<S>>(), 0x6f70);
               else
                  return 0;
            case gd::shape::result:
               if constexpr (shape_v<S> == gd::shape::result)
                  return fold(wire_signature<result_inner_t<S>>(), 0x6f70);
               else
                  return 0;
            case gd::shape::list:
               if constexpr (shape_v<S> == gd::shape::list)
                  return fold(wire_signature<element_t<S>>(), 0x6c69);
               else
                  return 0;
            default: return 0;
         }
      }

      // A list, through what can be null: a page size multiplies the cost of
      // what is selected on it.
      template <typename S>
      constexpr bool is_list() noexcept
      {
         using L = gd::logical_t<std::remove_cvref_t<S>>;
         if constexpr (gd::shape_of<L>() == gd::shape::list || gd::shape_of<L>() == gd::shape::tuple_list)
            return true;
         else if constexpr (gd::shape_of<L>() == gd::shape::nullable)
            return is_list<typename gd::nullable_inner<L>::type>();
         else if constexpr (gd::shape_of<L>() == gd::shape::result)
            return is_list<std::remove_cvref_t<decltype(*std::declval<const L&>())>>();
         else
            return false;
      }

      constexpr std::uint64_t text_signature(std::uint64_t hash, std::string_view text) noexcept
      {
         for (char c : text)
            hash = (hash ^ static_cast<unsigned char>(c)) * 0x0000'0100'0000'01b3ull;
         return (hash ^ 0xff) * 0x0000'0100'0000'01b3ull;
      }
      constexpr std::uint64_t ref_signature(std::uint64_t hash, const type_ref& t) noexcept
      {
         hash = text_signature(hash, t.named->name);
         return fold(hash, (std::uint64_t{t.depth} << 8) | t.nonnull);
      }
      constexpr std::uint64_t field_signature(const field_desc& f) noexcept
      {
         std::uint64_t hash = ref_signature(text_signature(signature_start, f.name), f.type);
         for (std::uint16_t a = 0; a < f.arg_count; ++a)
            hash = ref_signature(text_signature(hash, f.args[a].name), f.args[a].type);
         return hash;
      }

      template <typename T, bool Mutation>
      struct tables;
      template <typename T, typename Src>
      struct emitters;

      // ── Stored rows: what the bytes of a type are ───────────────────
      //
      // How a `stored<M, Fmt>` is read. Everything but `legacy` is placed
      // here, with every offset compared with the bytes it is read from and
      // nothing thrown; `legacy` is read through psio::view<M, Fmt>.
      enum class stored_kind : std::uint8_t
      {
         legacy,
         leaf,      // a leaf of the schema: its bytes are its PSSZ
         optional,  // std::optional<X>
         list,      // std::vector<X>
         record,    // a reflected record
      };

      template <typename M>
      inline constexpr bool is_std_vector_v = false;
      template <typename X, typename A>
      inline constexpr bool is_std_vector_v<std::vector<X, A>> = true;
      template <typename M>
      inline constexpr bool is_std_optional_v = false;
      template <typename X>
      inline constexpr bool is_std_optional_v<std::optional<X>> = true;

      template <typename M>
      concept decodable_leaf = requires(std::span<const char> bytes) {
         { ::psio::validate_pssz<M>(bytes).ok() } -> std::convertible_to<bool>;
         { ::psio::from_pssz<M>(::psio::trusted{bytes}) } -> std::convertible_to<M>;
      };

      // Member I of the reflected record M: the type it is stored as and the
      // format of its position.
      template <typename M, std::size_t I>
      using member_t = std::remove_cvref_t<typename pz::record_traits<M>::template member_type<I>>;
      template <typename M, std::size_t I>
      using member_format_t = typename ::psio::view_layout::traits<::psio::pssz>::template member_format<M, I>;

      template <typename M>
      consteval bool plain_record() noexcept
      {
         if constexpr (!(::psio::Reflected<M> && !std::is_enum_v<M> && !gd::is_tuple_v<M> && pz::Record<M>))
            return false;
         else if constexpr (reflect<M>::member_count == 0 || !pz::plain_members_v<M> ||
                            ::psio::format_should_dispatch_adapter_v<::psio::pssz, M>)
            return false;
         else
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               return ((std::is_same_v<member_t<M, Is>,
                                       std::remove_cvref_t<typename reflect<M>::template member_type<Is>>> &&
                        !::psio::has_as_override_v<typename pz::record_member_annotations<M, Is>::value_t>) &&
                       ...);
            }(std::make_index_sequence<reflect<M>::member_count>{});
      }

      template <typename M, typename Fmt>
      consteval stored_kind kind_of() noexcept
      {
         if constexpr (!std::is_same_v<Fmt, ::psio::pssz> || std::is_const_v<M> || std::is_volatile_v<M> ||
                       !std::is_same_v<gd::logical_t<M>, M>)
            return stored_kind::legacy;
         else if constexpr (gd::shape_of<M>() == gd::shape::leaf)
         {
            if constexpr (std::is_same_v<M, std::string_view> || std::is_same_v<M, ::psio::graphql::page_cursor>)
               return stored_kind::legacy;
            else if constexpr (std::is_arithmetic_v<M> || std::is_same_v<M, std::string>)
               return stored_kind::leaf;
            else if constexpr (decodable_leaf<M>)
               return stored_kind::leaf;
            else
               return stored_kind::legacy;
         }
         else if constexpr (gd::shape_of<M>() == gd::shape::nullable && is_std_optional_v<M>)
            return stored_kind::optional;
         else if constexpr (gd::shape_of<M>() == gd::shape::list && is_std_vector_v<M>)
         {
            using X = typename M::value_type;
            if constexpr (std::is_same_v<X, bool>)
               return stored_kind::legacy;
            else if constexpr (pz::is_fixed_v<X>)
               return pz::fixed_size_of<X>() != 0 ? stored_kind::list : stored_kind::legacy;
            else
               return stored_kind::list;
         }
         else if constexpr (gd::shape_of<M>() == gd::shape::object)
            return plain_record<M>() ? stored_kind::record : stored_kind::legacy;
         else
            return stored_kind::legacy;
      }

      // A leaf whose every byte pattern of the right size is a value with a
      // text: copied without a look.
      template <typename M>
      inline constexpr bool blind_leaf_v = std::is_integral_v<M> && !std::is_same_v<M, bool> &&
                                           pz::is_fixed_v<M> && pz::fixed_size_of<M>() == sizeof(M);
      template <typename M>
      inline constexpr bool plain_float_v = std::is_floating_point_v<M> && pz::is_fixed_v<M> &&
                                            pz::fixed_size_of<M>() == sizeof(M);

      // Whether the stored bytes of an M (a member, an element, a payload of
      // a stored record) are laid out as the answer's are when all of it is
      // selected. A record says so for its own frame only: whether a query
      // selects all of *it* is found by the scan.
      template <typename M>
      consteval bool spliceable() noexcept
      {
         constexpr stored_kind kind = kind_of<M, ::psio::pssz>();
         if constexpr (kind == stored_kind::leaf)
            return true;
         else if constexpr (kind == stored_kind::optional)
         {
            using X = typename M::value_type;
            return pz::optional_uses_selector_v<X> == can_be_empty<X>() && spliceable<X>();
         }
         else if constexpr (kind == stored_kind::list)
         {
            using X = typename M::value_type;
            if constexpr (pz::is_fixed_v<X>)
               return is_fixed<X>() && spliceable<X>();  // elements side by side, there and here
            else
               // An answer's offset table is 4 bytes wide.
               return ::psio::auto_pssz_width_v<std::vector<X>> == 4 && spliceable<X>();
         }
         else if constexpr (kind == stored_kind::record)
            return !pz::is_fixed_v<M>;  // behind an offset, there and here
         else
            return false;
      }

      // The offset width of T's stored record when a query that selects
      // every field in order gets exactly that record; 0 otherwise. As in
      // the Rust library (`Fields::STORED_WIDTH`): the type has no methods,
      // no flattened member and no `id`, is not definitionWillNotChange and
      // has no maxDynamicData; and, here, every member is stored as the
      // answer writes it.
      template <typename T>
      consteval std::size_t stored_width() noexcept
      {
         if constexpr (kind_of<T, ::psio::pssz>() != stored_kind::record)
            return 0;
         else if constexpr (gd::object_def<T>::slot_count != reflect<T>::member_count ||
                            ::psio::is_dwnc_v<T> || ::psio::max_dynamic_data_v<T>.has_value())
            return 0;
         else
         {
            using def      = gd::object_def<T>;
            const bool all = []<std::size_t... Is>(std::index_sequence<Is...>) {
               return ((!def::template is_flat<Is> && !def::template meta<Is>().is_id &&
                        !def::template meta<Is>().hidden &&
                        std::is_same_v<member_format_t<T, Is>, ::psio::pssz> && spliceable<member_t<T, Is>>()) &&
                       ...);
            }(std::make_index_sequence<reflect<T>::member_count>{});
            return all ? ::psio::auto_pssz_width_v<T> : 0;
         }
      }

      // ── scan ────────────────────────────────────────────────────────
      struct field_scan
      {
         bool                         fixed = false;
         std::uint32_t                size  = 0;
         std::optional<std::uint64_t> bound;  // of a variable field; nullopt: unbounded
         bool                         identity = false;  // the field selects all of its stored value
      };

      template <typename T>
      bool scan_set(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound);
      template <typename V>
      bool scan_union(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound);

      template <typename S>
      bool scan(context& c, bool has_set, std::uint32_t b, std::uint32_t e, int depth,
                std::optional<std::uint64_t>& bound)
      {
         using L = logical<S>;
         if constexpr (shape_v<S> == gd::shape::leaf)
         {
            if constexpr (is_fixed<S>())
               bound = fixed_size<S>();
            else
            {
               // What an enclosing record reserves for it: its cap, else its inferred bound.
               constexpr std::optional<std::size_t> reserved = ::psio::effective_max_dynamic_v<wire_t<S>>;
               bound = reserved ? std::optional<std::uint64_t>{*reserved} : std::nullopt;
            }
            return !has_set || c.fail("a selection set on a value that has no fields");
         }
         else if constexpr (shape_v<S> == gd::shape::nullable || shape_v<S> == gd::shape::result)
         {
            std::optional<std::uint64_t> inner;
            if constexpr (shape_v<S> == gd::shape::nullable)
            {
               if (!scan<nullable_inner_t<S>>(c, has_set, b, e, depth, inner))
                  return false;
            }
            else if (!scan<result_inner_t<S>>(c, has_set, b, e, depth, inner))
               return false;
            bound = inner ? std::optional<std::uint64_t>{1 + *inner} : std::nullopt;
            return true;
         }
         else if constexpr (shape_v<S> == gd::shape::union_)
            return has_set ? scan_union<L>(c, b, e, depth, bound) : c.fail("a union without a selection set");
         else if constexpr (shape_v<S> == gd::shape::object)
            return has_set ? scan_set<L>(c, b, e, depth + 1, bound) : c.fail("an object without a selection set");
         else if constexpr (shape_v<S> == gd::shape::tuple_list)
         {
            std::optional<std::uint64_t> inner;
            bound = std::nullopt;
            if (!scan<std::tuple_element_t<0, L>>(c, has_set, b, e, depth, inner))
               return false;
            c.identity = false;
            return true;
         }
         else
         {
            std::optional<std::uint64_t> inner;
            bound = std::nullopt;
            return scan<element_t<S>>(c, has_set, b, e, depth, inner);
         }
      }

      // What a request gives a parameter.
      struct given_value
      {
         enum kind_t : std::uint8_t { at, null, nothing, bad } kind = nothing;
         std::uint32_t from = 0;       // at: the offset, of the heap and the values after it
         const char*   why  = nullptr; // bad
      };

      // What the request gives parameter `index` (which the scan found to be
      // one of the query's): where its value is, null, or nothing.
      inline given_value parameter(const context& c, std::uint8_t index) noexcept
      {
         const auto u16 = [](const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); };
         const std::uint8_t* entry  = c.params + 4 * std::size_t{index};
         const std::uint16_t flags  = u16(entry);
         const std::uint8_t* values = c.heap + c.n_heap;
         const std::uint32_t o      = u16(values + 2 + 2 * std::size_t{index});
         if (o == 0)
         {
            if (flags & PARAM_DEFAULT)
               return {given_value::at, u16(entry + 2), nullptr};
            if (flags & PARAM_REQUIRED)
               return {given_value::bad, 0, "a required parameter has no value"};
            return {given_value::nothing, 0, nullptr};
         }
         if (o == 1)
         {
            if (flags & PARAM_REQUIRED)
               return {given_value::bad, 0, "null for a parameter that is not nullable"};
            return {given_value::null, 0, nullptr};
         }
         if (o < 2 + 2 * c.n_params || o > c.n_values)
            return {given_value::bad, 0, "a parameter value outside the request's values"};
         return {given_value::at, c.n_heap + o, nullptr};
      }

      inline bool skip_args(context& c, std::uint32_t& at, std::uint32_t e, std::size_t params)
      {
         // The index after the last argument given: they ascend, each once.
         unsigned next = 0;
         for (;;)
         {
            if (at >= e)
               return c.fail("arguments run past the selection set");
            const std::uint16_t a     = c.unit(at++);
            const unsigned      src   = (a >> 8) & 3;
            const unsigned      index = (a >> 10) & 31u;
            if (index >= params)
               return c.fail("no such argument");
            if (index < next)
               return c.fail(argument_order);
            next = index + 1;
            // Also what a query without parameters gets for this source.
            if (src == PARAMETER && (a & 0xFFu) >= c.n_params)
               return c.fail(c.n_params == 0 ? "no such argument" : "no such parameter");
            if (src == 1 && (at >= e || c.unit(at++) > c.n_heap))
               return c.fail("an argument value outside the heap");
            if (a & 0x8000)
               return true;
         }
      }

      // The page size a field's arguments give: the value of `first`, else
      // of `last` (the units at `at` were checked by skip_args), each read
      // at the width its argument is declared with. A page size that is a
      // parameter is the one this request gives.
      inline std::optional<std::uint32_t> page_size(const context& c, std::uint32_t at, field_cost cost)
      {
         std::optional<std::uint32_t> first, last;
         // An integer of the argument's width; a negative one is no page,
         // one past 32 bits is the largest page there is.
         const auto page = [&](std::size_t from, page_int as) -> std::optional<std::uint32_t> {
            const std::uint8_t* bytes = as.bytes ? c.value_bytes(from, as.bytes) : nullptr;
            if (!bytes)
               return std::nullopt;
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < as.bytes; ++i)
               value |= std::uint64_t{bytes[i]} << (8 * i);
            if (as.is_signed && (bytes[as.bytes - 1] & 0x80))
               return 0;
            return value > 0xFFFF'FFFFu ? 0xFFFF'FFFFu : static_cast<std::uint32_t>(value);
         };
         for (;;)
         {
            const std::uint16_t          a     = c.unit(at++);
            const int                    param = (a >> 10) & 31;
            const unsigned               src   = (a >> 8) & 3;
            const bool                   is_first = param == cost.first, is_last = !is_first && param == cost.last;
            const page_int               as    = is_first ? cost.first_int : is_last ? cost.last_int : page_int{};
            std::optional<std::uint32_t> value;
            if (src == 0)
            {
               if (as.bytes)
                  value = a & 0xFFu;
            }
            else if (src == 1)
               value = page(c.unit(at++), as);
            else if (src == PARAMETER)
            {
               const given_value given = parameter(c, static_cast<std::uint8_t>(a));
               if (given.kind == given_value::at)
                  value = page(given.from, as);
            }
            if (is_first)
               first = value;
            else if (is_last)
               last = value;
            if (a & 0x8000)
               return first ? first : last;
         }
      }

      template <typename V>
      bool scan_field(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth, field_scan& fs,
                      std::size_t params, std::uint64_t signature, field_cost cost = {})
      {
         c.signature          = fold(c.signature, signature);
         std::uint32_t length = 0;
         if (u & SET)
         {
            if (at >= e)
               return c.fail("truncated selection set");
            length = c.unit(at++);
         }
         const bool                   costed = c.lim.max_complexity.has_value();
         std::optional<std::uint32_t> own_page;
         if (u & ARGS)
         {
            if (params == 0)
               return c.fail("arguments on a field that takes none");
            const std::uint32_t args = at;
            if (!skip_args(c, at, e, params))
               return false;
            if (costed)
               own_page = page_size(c, args, cost);
         }
         if (length > e - at)
            return c.fail("a selection set longer than its parent");
         // When a cost limit is set: the cost of what is selected beneath,
         // times the page size of a list.
         const std::uint64_t                above     = c.cost;
         const std::optional<std::uint32_t> inherited = std::exchange(c.page, std::nullopt);
         std::uint64_t                      multiplier = 1;
         if (costed)
         {
            c.cost = 0;
            if constexpr (is_list<V>())
               multiplier = own_page ? *own_page : inherited ? *inherited : c.lim.default_list_size;
            else
               c.page = own_page;  // for the first list beneath (a connection's edges)
         }
         // A leaf leaves this as it is; an object or a union says what it found.
         c.identity = true;
         if (!scan<V>(c, (u & SET) != 0, at, at + length, depth, fs.bound))
            return false;
         fs.identity = c.identity && !(u & ARGS);
         if (costed)
         {
            constexpr std::uint64_t most = ~std::uint64_t{0};
            const std::uint64_t beneath = multiplier != 0 && c.cost > most / multiplier ? most : c.cost * multiplier;
            const std::uint64_t own     = above > most - cost.cost ? most : above + cost.cost;
            c.cost                      = own > most - beneath ? most : own + beneath;
            c.page.reset();
         }
         at += length;
         fs.fixed = is_fixed<V>();
         fs.size  = fixed_size<V>();
         return true;
      }

      using scan_fn = bool (*)(context&, std::uint16_t, std::uint32_t&, std::uint32_t, int, field_scan&);

      template <typename T, bool Mutation>
      bool scan_set_of(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound)
      {
         if (depth > max_depth)
            return c.fail(too_deep);
         if (b == e)
            return c.fail("an empty selection set");
         std::uint64_t k = 1, r = 0;
         bool          bounded     = true;
         std::uint32_t fixed_bytes = 0, slot_count = 0;
         // Whether the fields selected so far are the type's own, in order, whole.
         bool        in_order  = true;
         std::size_t next_slot = 0;
         for (std::uint32_t at = b; at < e;)
         {
            const std::uint16_t u    = c.unit(at++);
            const std::size_t   slot = u & 0x0FFF;
            if (u & 0xC000)
               return c.fail(no_field);
            in_order = in_order && slot == next_slot;
            ++next_slot;
            if (slot == TYPENAME)
            {
               if (u & (SET | ARGS))
                  return c.fail(no_field);
               c.signature = fold(c.signature, typename_signature);
               ++k, ++slot_count;
               bounded  = false;
               in_order = false;
               continue;
            }
            if (slot >= tables<T, Mutation>::scan.size() || !tables<T, Mutation>::scan[slot])
               return c.fail(no_field);
            field_scan fs;
            if (!tables<T, Mutation>::scan[slot](c, u, at, e, depth, fs))
               return false;
            in_order = in_order && fs.identity;
            if (fs.fixed)
               r += fs.size, fixed_bytes += fs.size;
            else
            {
               ++k, ++slot_count;
               if (fs.bound)
                  r += *fs.bound;
               else
                  bounded = false;
            }
         }
         const std::uint8_t w = !bounded ? 4 : k + r <= 0xFF ? 1 : 2 * k + r <= 0xFFFF ? 2 : 4;
         constexpr std::size_t stored = Mutation ? 0 : stored_width<T>();
         c.identity = in_order && stored != 0 && next_slot == tables<T, Mutation>::size && stored == w;
         c.info[b]  = {w, fixed_bytes + slot_count * w, c.identity};
         bound                = bounded ? std::optional<std::uint64_t>{k * w + r} : std::nullopt;
         return true;
      }
      template <typename T>
      bool scan_set(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound)
      {
         return scan_set_of<T, false>(c, b, e, depth, bound);
      }

      template <typename V>
      bool scan_union(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound)
      {
         // A member nothing is selected on is an empty record: one byte.
         std::optional<std::uint64_t> widest = 1;
         int                          last   = -1;
         for (std::uint32_t at = b; at < e;)
         {
            const std::uint16_t u     = c.unit(at);
            const int           index = u & 0x0FFF;
            if ((u & 0xF000) != ON || index >= static_cast<int>(std::variant_size_v<V>) || index <= last ||
                at + 1 >= e)
               return c.fail("a union needs one type condition per member, in order");
            const std::uint32_t length = c.unit(at + 1);
            at += 2;
            if (length == 0 || length > e - at)
               return c.fail("a selection set longer than its parent");
            c.signature = fold(c.signature, member_signature(static_cast<std::size_t>(index)));
            std::optional<std::uint64_t> member;
            const bool ok = [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               bool good = true;
               ((static_cast<int>(Is) == index
                    ? (void)(good = scan_set<std::variant_alternative_t<Is, V>>(c, at, at + length, depth + 1, member))
                    : (void)0),
                ...);
               return good;
            }(std::make_index_sequence<std::variant_size_v<V>>{});
            if (!ok)
               return false;
            widest = widest && member ? std::optional<std::uint64_t>{std::max(*widest, *member)} : std::nullopt;
            at += length;
            last = index;
         }
         bound      = widest ? std::optional<std::uint64_t>{*widest + 1} : std::nullopt;
         c.identity = false;
         return true;
      }

      // ── emit ────────────────────────────────────────────────────────
      struct record_state
      {
         std::size_t  fixed_start;
         std::size_t  at;
         std::size_t  keep_at;   // `at` after the last field that is not an absent optional
         std::size_t  keep_out;  // out->size() then
         std::uint8_t w;
      };

      inline void put_width(char* to, std::uint64_t v, std::size_t w) noexcept { std::memcpy(to, &v, w); }

      template <typename S>
      bool emit(context& c, S& s, std::uint32_t b, std::uint32_t e);

      // Whether a leaf has a text: the response is read as JSON, so a value
      // without one (a string that is not UTF-8, an enum value without a
      // name, a float that is not finite, a custom type's refusal) is a
      // field error here, with the message the text engine gives. The types
      // that always have one cost nothing; a string costs a scan for a byte
      // outside ASCII, and only then the full check.
      template <typename L>
      bool leaf_has_text(context& c, const L& value)
      {
         if constexpr (std::is_same_v<L, ::psio::graphql::page_cursor> || gd::is_bytes_v<L> ||
                       (std::is_arithmetic_v<L> && !std::is_floating_point_v<L>))
            return true;
         else if constexpr (ReflectedEnum<L> && !gd::is_text_adapter_v<L>)
         {
            if (reflect_enum<L>::name_of(value))
               return true;
            return c.rise(std::string{"Enum \""} + std::string{gd::leaf_meta_of<L>().name} +
                          "\" has no name for this value.");
         }
         else
         {
            if constexpr (std::is_floating_point_v<L>)
            {
               if (value == value && value - value == 0)
                  return true;
            }
            else if constexpr (gd::is_string_v<L>)
            {
               const std::string_view text{value};
               bool                   ascii = true;
               for (const char ch : text)
                  ascii = ascii && static_cast<unsigned char>(ch) < 0x80;
               if (ascii)
                  return true;
            }
            std::string    scratch;
            // Not fail-fast: the writer records why, and nothing is thrown.
            gd::ji::writer w{scratch, "ijson", false};
            if constexpr (std::is_same_v<L, std::string_view>)
               gd::ji::write_string(w, value, true);
            else
               gd::ji::encode_value<::psio::ijson, gd::ji::int_mode::natural>(value, w);
            if (w.err.empty())
               return true;
            std::string_view what = w.err;
            if (const auto colon = what.find(": "); colon != std::string_view::npos && colon < 8)
               what.remove_prefix(colon + 2);
            return c.rise(std::string{"Cannot represent value: "} + std::string{what});
         }
      }

      // A leaf's PSSZ, from a value or from a view of the encoded row.
      template <typename S>
      bool emit_leaf(context& c, S& s)
      {
         using U = std::remove_cvref_t<S>;
         using L = logical<S>;
         using W = wire_t<S>;
         std::vector<char>& out = *c.out;
         const auto append = [&](const auto& value) {
            if (!leaf_has_text<L>(c, static_cast<const L&>(value)))
               return false;
            if constexpr (std::is_same_v<L, ::psio::graphql::page_cursor>)
            {
               static constexpr char digits[] = "0123456789ABCDEF";
               for (unsigned char byte : value.key)
               {
                  out.push_back(digits[byte >> 4]);
                  out.push_back(digits[byte & 15]);
               }
               return true;
            }
            else if constexpr (std::is_same_v<L, std::string_view>)
            {
               out.insert(out.end(), value.begin(), value.end());
               return true;
            }
            else
               return ::psio::encode_pssz_checked(::psio::pssz{}, static_cast<const W&>(value), out).ok() ||
                      c.fail("a value that cannot be encoded");
         };
         if constexpr (gd::is_view_v<U>)
         {
            if constexpr (requires { s.view_(); })
            {
               const std::string_view text = s.view_();
               if (!leaf_has_text<std::string_view>(c, text))
                  return false;
               out.insert(out.end(), text.begin(), text.end());
               return true;
            }
            else if constexpr (requires { { s.get() } -> std::convertible_to<L>; })
               return append(static_cast<L>(s.get()));
            else
               return append(s.unpack());
         }
         else
            return append(s);
      }

      template <typename S>
      bool is_absent(S& s)
      {
         using U = std::remove_cvref_t<S>;
         if constexpr (gd::is_buffer_v<U>)
         {
            auto v = ::psio::as_view(s);
            return is_absent(v);
         }
         else if constexpr (gd::is_reference_wrapper_v<U>)
            return is_absent(s.get());
         else if constexpr (shape_v<S> == gd::shape::nullable)
            return !s;
         else if constexpr (shape_v<S> == gd::shape::result)
            return !s.has_value();
         else
            return false;
      }

      template <typename S, typename Inner>
      bool emit_optional(context& c, S& s, bool present, std::uint32_t b, std::uint32_t e)
      {
         std::vector<char>& out  = *c.out;
         const std::size_t  mark = out.size(), slots = c.slots.size(), offsets = c.offsets.size(),
                            path = c.path.size();
         if (!present)
         {
            if constexpr (can_be_empty<Inner>())
               out.push_back(0);
            c.absent = true;
            return true;
         }
         if constexpr (can_be_empty<Inner>())
            out.push_back(1);
         auto&& inner = *s;
         if (emit(c, inner, b, e))
         {
            c.absent = false;
            return true;
         }
         if (!c.bubbling)
            return false;
         // A failure below rose to here: this position is null instead.
         c.bubbling = false;
         out.resize(mark);
         c.slots.resize(slots);
         c.offsets.resize(offsets);
         c.path.resize(path);
         if constexpr (can_be_empty<Inner>())
            out.push_back(0);
         c.absent = true;
         return true;
      }

      template <typename R>
      bool emit_range(context& c, R&& range, std::uint32_t b, std::uint32_t e)
      {
         using X = std::remove_cvref_t<decltype(*std::begin(range))>;
         std::vector<char>& out = *c.out;
         if constexpr (is_fixed<X>())
         {
            for (auto&& item : range)
            {
               if (out.size() > c.lim.max_response_bytes)
                  return c.fail(too_large);
               if (!emit(c, item, b, e))
                  return false;
            }
            return true;
         }
         else
         {
            // The count is known only after the range is walked (it may be
            // lazy): write the elements, then put the offset table before them.
            const std::size_t first  = out.size();
            const std::size_t marks  = c.offsets.size();
            std::uint32_t     index  = 0;
            for (auto&& item : range)
            {
               if (out.size() > c.lim.max_response_bytes)
                  return c.fail(too_large);
               c.offsets.push_back(static_cast<std::uint32_t>(out.size() - first));
               c.path.push_back(INDEX | index++);
               const bool ok = emit(c, item, b, e);
               c.path.pop_back();
               if (!ok)
                  return false;
            }
            const std::size_t count = c.offsets.size() - marks, table = 4 * count;
            out.insert(out.begin() + static_cast<std::ptrdiff_t>(first), table, 0);
            for (std::size_t i = 0; i < count; ++i)
               put_width(out.data() + first + 4 * i, table + c.offsets[marks + i], 4);
            c.offsets.resize(marks);
            return true;
         }
      }

      template <typename T, typename Src>
      bool emit_set(context& c, Src& source, std::uint32_t b, std::uint32_t e);
      template <typename S>
      bool emit_plain(context& c, S& s, std::uint32_t b, std::uint32_t e);

      // ── Stored rows: emit ───────────────────────────────────────────
      using gd::is_stored_v;
      template <typename U>
      inline constexpr bool is_placed_v = false;
      template <typename M>
      inline constexpr bool is_placed_v<placed<M>> = true;

      // A psio::view fails on a member it cannot place (psio::codec_abort):
      // where that is an exception, the query is refused.
      template <typename F>
      bool guarded(context& c, F&& f)
      {
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
         try
         {
            return f();
         }
         catch (const ::psio::codec_exception&)
         {
            return c.fail(stored_row);
         }
#else
         (void)c;
         return f();
#endif
      }

      template <typename M>
      struct placed
      {
         static constexpr std::size_t count = reflect<M>::member_count;
         std::span<const char>                              bytes;
         std::array<::psio::detail::pssz_field_span, count> spans;
         bool unknown = false;  // the writer wrote slots this type does not list
      };

      // Parses the frame of the record in `bytes`: false when the bytes are
      // not one (docs/pssz-spec.md 7; what the decoder's frame parser refuses).
      template <typename M>
      [[nodiscard]] bool place(placed<M>& row, std::span<const char> bytes) noexcept
      {
         constexpr std::size_t W      = ::psio::auto_pssz_width_v<M>;
         static constexpr auto layout = pz::record_layout<W, M>(std::make_index_sequence<placed<M>::count>{});
         row.bytes = bytes;
         // (A frame whose last slot is an absent optional is not one: a value
         // has one encoding, docs/pssz-spec.md 7.2.)
         return ::psio::detail::pssz_record_spans_inline<W>(bytes, 0, bytes.size(), ::psio::is_dwnc_v<M>, layout,
                                                            row.spans, row.unknown)
                   .ok() &&
                !pz::record_has_unpruned_tail<M>(bytes, row.spans, row.unknown,
                                                 std::make_index_sequence<placed<M>::count>{});
      }

      template <typename M, std::size_t I>
      stored<member_t<M, I>, member_format_t<M, I>> member_of(const placed<M>& row) noexcept
      {
         const auto& at = row.spans[I];
         if (at.present)
            return {row.bytes.subspan(at.begin, at.end - at.begin)};
         // A trailing optional the writer did not write: None.
         if constexpr (pz::omittable_field_v<M, I>)
         {
            if constexpr (pz::optional_uses_selector_v<typename member_t<M, I>::value_type>)
            {
               static constexpr char none = 0;
               return {std::span<const char>{&none, 1}};
            }
         }
         return {std::span<const char>{}};
      }

      // The stored optional<X> in `bytes`: 1 with its payload, 0 for None,
      // -1 when the bytes are neither.
      template <typename X>
      int open_optional(std::span<const char> bytes, std::span<const char>& payload) noexcept
      {
         if constexpr (pz::optional_uses_selector_v<X>)
         {
            if (bytes.empty())
               return -1;
            const auto selector = static_cast<unsigned char>(bytes[0]);
            if (selector > 1 || (selector == 0 && bytes.size() != 1))
               return -1;
            payload = bytes.subspan(1);
            return selector;
         }
         else
         {
            payload = bytes;
            return bytes.empty() ? 0 : 1;
         }
      }
      template <typename X>
      struct stored_opt
      {
         std::span<const char> payload;
         stored<X>             operator*() const noexcept { return {payload}; }
      };

      // A stored std::vector<E> whose offsets were checked (open_list): a
      // range of its elements.
      template <typename E>
      struct stored_list
      {
         static constexpr std::size_t W = ::psio::auto_pssz_width_v<std::vector<E>>;
         std::span<const char>        bytes;
         std::size_t                  count = 0;

         std::span<const char> element(std::size_t i) const noexcept
         {
            if constexpr (pz::is_fixed_v<E>)
               return bytes.subspan(i * pz::fixed_size_of<E>(), pz::fixed_size_of<E>());
            else
            {
               const std::size_t start = pz::read_offset<W>(bytes, i * W);
               const std::size_t stop  = i + 1 < count ? pz::read_offset<W>(bytes, (i + 1) * W) : bytes.size();
               return bytes.subspan(start, stop - start);
            }
         }
         struct iterator
         {
            const stored_list* list;
            std::size_t        i;
            stored<E>          operator*() const noexcept { return {list->element(i)}; }
            iterator&          operator++() noexcept
            {
               ++i;
               return *this;
            }
            bool operator!=(const iterator& other) const noexcept { return i != other.i; }
            bool operator==(const iterator& other) const noexcept { return i == other.i; }
         };
         iterator begin() const noexcept { return {this, 0}; }
         iterator end() const noexcept { return {this, count}; }
      };
      template <typename E>
      [[nodiscard]] bool open_list(stored_list<E>& list, std::span<const char> bytes) noexcept
      {
         list.bytes = bytes;
         if constexpr (pz::is_fixed_v<E>)
         {
            constexpr std::size_t size = pz::fixed_size_of<E>();
            list.count                 = bytes.size() / size;
            return bytes.size() % size == 0;
         }
         else
         {
            constexpr std::size_t W = stored_list<E>::W;
            if (bytes.empty())
               return true;  // an empty list is no bytes
            if (bytes.size() < W)
               return false;
            // The table ends where the first element begins; each element
            // ends where the next begins, the last where the list ends.
            const std::size_t first = pz::read_offset<W>(bytes, 0);
            if (first == 0 || first % W != 0 || first > bytes.size())
               return false;
            list.count           = first / W;
            std::size_t previous = first;
            for (std::size_t i = 1; i < list.count; ++i)
            {
               const std::size_t offset = pz::read_offset<W>(bytes, i * W);
               if (offset < previous || offset > bytes.size())
                  return false;
               previous = offset;
            }
            return true;
         }
      }

      // Bytes that are a value whatever they are: a list of bytes.
      template <typename M>
      inline constexpr bool blind_bytes_v = false;
      template <typename X, typename A>
         requires(std::is_integral_v<X> && !std::is_same_v<X, bool> && sizeof(X) == 1)
      inline constexpr bool blind_bytes_v<std::vector<X, A>> = gd::is_bytes_v<std::vector<X, A>>;

      // A stored leaf: copied when its bytes are its value and its value has
      // a text; a leaf of another kind is validated, decoded and written.
      template <typename M>
      bool emit_stored_leaf(context& c, std::span<const char> bytes)
      {
         std::vector<char>& out = *c.out;
         if constexpr (std::is_same_v<M, bool>)
         {
            if (bytes.size() != 1 || static_cast<unsigned char>(bytes[0]) > 1)
               return c.fail(stored_row);
         }
         else if constexpr (blind_leaf_v<M>)
         {
            if (bytes.size() != sizeof(M))
               return c.fail(stored_row);
         }
         else if constexpr (plain_float_v<M>)
         {
            if (bytes.size() != sizeof(M))
               return c.fail(stored_row);
            M value;
            std::memcpy(&value, bytes.data(), sizeof(M));
            if (!leaf_has_text<M>(c, value))
               return false;
         }
         else if constexpr (std::is_same_v<M, std::string>)
         {
            if (!leaf_has_text<std::string_view>(c, std::string_view{bytes.data(), bytes.size()}))
               return false;
         }
         else if constexpr (blind_bytes_v<M>)
         {
         }
         else
         {
            if (!::psio::validate_pssz<M>(bytes).ok())
               return c.fail(stored_row);
            const M value = ::psio::from_pssz<M>(::psio::trusted{bytes});
            return emit_leaf(c, value);
         }
         out.insert(out.end(), bytes.begin(), bytes.end());
         return true;
      }

      // Whether the stored bytes of an M are, byte for byte, what writing
      // every part of it would append: each record a canonical frame of the
      // fields its type lists, each leaf a value with a text. Nothing is
      // written and no error is recorded: where this says no, the value is
      // written part by part, and that says what is wrong with it.
      template <typename M>
      bool look(context& c, std::span<const char> bytes)
      {
         constexpr stored_kind kind = kind_of<M, ::psio::pssz>();
         if constexpr (kind == stored_kind::leaf)
         {
            if constexpr (std::is_same_v<M, bool>)
               return bytes.size() == 1 && static_cast<unsigned char>(bytes[0]) <= 1;
            else if constexpr (blind_leaf_v<M>)
               return bytes.size() == sizeof(M);
            else if constexpr (plain_float_v<M>)
            {
               if (bytes.size() != sizeof(M))
                  return false;
               M value;
               std::memcpy(&value, bytes.data(), sizeof(M));
               return leaf_has_text<M>(c, value);
            }
            else if constexpr (std::is_same_v<M, std::string>)
               return leaf_has_text<std::string_view>(c, std::string_view{bytes.data(), bytes.size()});
            else if constexpr (blind_bytes_v<M>)
               return true;
            else
            {
               if (!::psio::validate_pssz<M>(bytes).ok())
                  return false;
               const M value = ::psio::from_pssz<M>(::psio::trusted{bytes});
               if (!leaf_has_text<M>(c, value))
                  return false;
               // Its bytes may not be the ones it is written with.
               c.scratch.clear();
               return ::psio::encode_pssz_checked(::psio::pssz{}, value, c.scratch).ok() &&
                      c.scratch.size() == bytes.size() &&
                      std::memcmp(c.scratch.data(), bytes.data(), bytes.size()) == 0;
            }
         }
         else if constexpr (kind == stored_kind::optional)
         {
            using X = typename M::value_type;
            std::span<const char> payload;
            const int             present = open_optional<X>(bytes, payload);
            return present == 0 || (present == 1 && look<X>(c, payload));
         }
         else if constexpr (kind == stored_kind::list)
         {
            using X = typename M::value_type;
            stored_list<X> list;
            if (!open_list(list, bytes))
               return false;
            if constexpr (!blind_leaf_v<X>)
               for (std::size_t i = 0; i < list.count; ++i)
                  if (!look<X>(c, list.element(i)))
                     return false;
            return true;
         }
         else if constexpr (kind == stored_kind::record)
         {
            if constexpr (stored_width<M>() == 0)
               return false;
            else
            {
               placed<M> row;
               // A row with a slot its type does not list (a later version
               // wrote it) has more than the query selects.
               if (!place(row, bytes) || row.unknown)
                  return false;
               return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                  return ((!row.spans[Is].present || look<member_t<M, Is>>(c, member_of<M, Is>(row).bytes)) && ...);
               }(std::make_index_sequence<placed<M>::count>{});
            }
         }
         else
            return false;
      }

      template <typename M, typename Fmt>
      bool emit_stored(context& c, const stored<M, Fmt>& s, std::uint32_t b, std::uint32_t e)
      {
         constexpr stored_kind kind = kind_of<M, Fmt>();
         if constexpr (kind == stored_kind::legacy)
         {
            ::psio::view<M, Fmt, ::psio::storage::const_borrow> v{s.bytes};
            return guarded(c, [&] { return emit_plain(c, v, b, e); });
         }
         else if constexpr (kind == stored_kind::leaf)
            return emit_stored_leaf<M>(c, s.bytes);
         else if constexpr (kind == stored_kind::optional)
         {
            using X = typename M::value_type;
            stored_opt<X> inner;
            const int     present = open_optional<X>(s.bytes, inner.payload);
            if (present < 0)
               return c.fail(stored_row);
            return emit_optional<const stored_opt<X>, X>(c, inner, present != 0, b, e);
         }
         else if constexpr (kind == stored_kind::list)
         {
            using X = typename M::value_type;
            stored_list<X> list;
            if (!open_list(list, s.bytes))
               return c.fail(stored_row);
            if constexpr (blind_leaf_v<X>)
            {
               c.out->insert(c.out->end(), s.bytes.begin(), s.bytes.end());
               return true;
            }
            else
               return emit_range(c, list, b, e);
         }
         else
         {
            if constexpr (stored_width<M>() != 0)
               if (c.info[b].identity)
               {
                  // The whole record is selected: its bytes are the answer's.
                  c.quiet          = true;
                  const bool whole = look<M>(c, s.bytes);
                  c.quiet          = false;
                  if (whole)
                  {
                     if (c.out->size() > c.lim.max_response_bytes)
                        return c.fail(too_large);
                     c.out->insert(c.out->end(), s.bytes.begin(), s.bytes.end());
#if defined(PSIO_PQL_COUNT_SPLICES)
                     ++spliced_records;
#endif
                     return true;
                  }
               }
            placed<M> row;
            if (!place(row, s.bytes))
               return c.fail(stored_row);
            return emit_set<M, const placed<M>>(c, row, b, e);
         }
      }

      template <typename U>
      inline constexpr stored_kind view_kind_v = stored_kind::legacy;
      template <typename T, typename F, ::psio::storage St>
         requires requires(const ::psio::view<T, F, St>& v) {
            { v._psio_data() } -> std::convertible_to<std::span<const char>>;
         }
      inline constexpr stored_kind view_kind_v<::psio::view<T, F, St>> = kind_of<T, F>();
      template <typename U>
      struct stored_of;
      template <typename T, typename F, ::psio::storage St>
      struct stored_of<::psio::view<T, F, St>>
      {
         using type = stored<T, F>;
      };

      template <typename S>
      bool emit(context& c, S& s, std::uint32_t b, std::uint32_t e)
      {
         using U = std::remove_cvref_t<S>;
         if constexpr (is_stored_v<U>)
            return emit_stored(c, s, b, e);
         else if constexpr (gd::is_view_v<U>)
         {
            if constexpr (view_kind_v<U> != stored_kind::legacy)
            {
               // (A view of nothing reads as zero / empty: the view says so.)
               const std::span<const char> bytes = s._psio_data();
               if (bytes.data() != nullptr)
               {
                  const typename stored_of<U>::type row{bytes};
                  return emit_stored(c, row, b, e);
               }
            }
            return guarded(c, [&] { return emit_plain(c, s, b, e); });
         }
         else
            return emit_plain(c, s, b, e);
      }

      template <typename S>
      bool emit_plain(context& c, S& s, std::uint32_t b, std::uint32_t e)
      {
         using U = std::remove_cvref_t<S>;
         using L = logical<S>;
         std::vector<char>& out = *c.out;
         if constexpr (gd::is_buffer_v<U>)
         {
            auto v = ::psio::as_view(s);
            return emit(c, v, b, e);
         }
         else if constexpr (gd::is_reference_wrapper_v<U>)
            return emit(c, s.get(), b, e);
         else if constexpr (gd::is_nested_source_v<U>)
         {
            if constexpr (gd::is_view_v<U>)
            {
               auto inner = s.get();
               return emit(c, inner, b, e);
            }
            else
            {
               auto inner = s.view();
               return emit(c, inner, b, e);
            }
         }
         else if constexpr (shape_v<S> == gd::shape::leaf)
            return emit_leaf(c, s);
         else if constexpr (shape_v<S> == gd::shape::nullable)
            return emit_optional<S, nullable_inner_t<S>>(c, s, static_cast<bool>(s), b, e);
         else if constexpr (shape_v<S> == gd::shape::result)
         {
            if (!s.has_value())
               c.field_failed(std::string_view{s.error()});
            return emit_optional<S, result_inner_t<S>>(c, s, s.has_value(), b, e);
         }
         else if constexpr (shape_v<S> == gd::shape::union_)
         {
            // The member's index, then the member under its own selection
            // (an empty record when nothing is selected on it).
            const std::size_t index = s.index();
            out.push_back(static_cast<char>(index));
            for (std::uint32_t at = b; at < e;)
            {
               const std::uint32_t length = c.unit(at + 1);
               if (static_cast<std::size_t>(c.unit(at) & 0x0FFF) == index)
               {
                  if constexpr (gd::is_view_v<U>)
                     return s.visit([&](auto alternative) { return emit(c, alternative, at + 2, at + 2 + length); });
                  else
                     return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                        bool ok = true;
                        ((index == Is ? (void)(ok = emit(c, *std::get_if<Is>(&s), at + 2, at + 2 + length)) : (void)0),
                         ...);
                        return ok;
                     }(std::make_index_sequence<std::variant_size_v<L>>{});
               }
               at += 2 + length;
            }
            out.push_back(0);
            return true;
         }
         else if constexpr (shape_v<S> == gd::shape::tuple_list)
         {
            // A tuple of one type: a list of its elements.
            const std::size_t table = out.size();
            using X                 = std::tuple_element_t<0, L>;
            if constexpr (!is_fixed<X>())
               out.resize(table + 4 * std::tuple_size_v<L>);
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               bool ok = true;
               const auto one = [&](std::size_t i, auto&& item) {
                  if (!ok)
                     return;
                  if constexpr (!is_fixed<X>())
                  {
                     if (out.size() > c.lim.max_response_bytes)
                     {
                        ok = c.fail(too_large);
                        return;
                     }
                     put_width(out.data() + table + 4 * i, out.size() - table, 4);
                     // As an element of any list: its index is in the path
                     // of an error beneath it.
                     c.path.push_back(INDEX | static_cast<std::uint32_t>(i));
                     ok = emit(c, item, b, e);
                     c.path.pop_back();
                  }
                  else
                     ok = emit(c, item, b, e);
               };
               (one(Is, gd::object_def<L>::template get<Is>(s)), ...);
               return ok;
            }(std::make_index_sequence<std::tuple_size_v<L>>{});
         }
         else if constexpr (shape_v<S> == gd::shape::object)
         {
            if constexpr (gd::is_view_v<U> || gd::is_pair_source_v<U>)
               return emit_set<L, const U>(c, s, b, e);
            else
               return emit_set<L, const L>(c, s, b, e);
         }
         else
            return emit_range(c, s, b, e);
      }

      // The value of one record field: inline when fixed, else an offset
      // slot and the payload.
      template <typename S>
      bool emit_value(context& c, S& s, std::uint32_t b, std::uint32_t e, record_state& r)
      {
         std::vector<char>& out = *c.out;
         if constexpr (is_fixed<S>())
         {
            const std::size_t start = out.size();
            if (!emit(c, s, b, e))
               return false;
            if (out.size() - start != fixed_size<S>())
               return c.fail("a fixed-size value of another size");
            std::memcpy(out.data() + r.at, out.data() + start, fixed_size<S>());
            out.resize(start);
            r.at += fixed_size<S>();
         }
         else
         {
            const std::uint64_t offset = out.size() - r.fixed_start;
            if (r.w < 4 && (offset >> (8 * r.w)) != 0)
               return c.fail("an offset does not fit its width");
            put_width(out.data() + r.at, offset, r.w);
            c.slots.push_back(static_cast<std::uint32_t>(r.at));
            r.at += r.w;
            if (!emit(c, s, b, e))
               return false;
            if constexpr (is_nullable_v<S>)
               if (c.absent)
                  return true;  // a candidate for trailing pruning
         }
         r.keep_at  = r.at;
         r.keep_out = out.size();
         return true;
      }

      template <typename M, typename Fmt>
      bool emit_stored_id(context& c, const stored<M, Fmt>& s, record_state& r);

      // An `id` member: its digits, or its text.
      template <typename S>
      bool emit_id(context& c, S& s, record_state& r)
      {
         using U = std::remove_cvref_t<S>;
         if constexpr (gd::is_buffer_v<U>)
         {
            auto v = ::psio::as_view(s);
            return emit_id(c, v, r);
         }
         else if constexpr (is_stored_v<U>)
            return emit_stored_id(c, s, r);
         else if constexpr (shape_v<S> == gd::shape::nullable)
         {
            // The field is an optional string (`ID`, not `ID!`): a present
            // id is written as one, after the selector byte.
            std::optional<std::string> text;
            if (s)
            {
               auto&& inner = *s;
               using I      = std::remove_cvref_t<decltype(inner)>;
               if constexpr (std::is_integral_v<logical<I>> && !std::is_same_v<logical<I>, bool>)
               {
                  if constexpr (gd::is_view_v<I>)
                     text = std::to_string(inner.get());
                  else
                     text = std::to_string(inner);
               }
               else if constexpr (gd::is_view_v<I>)
                  text = std::string{inner.view_()};
               else if constexpr (std::is_constructible_v<std::string, const I&>)
                  text = std::string{inner};
               else
                  return emit_id(c, inner, r);
            }
            return emit_value(c, text, 0, 0, r);
         }
         else if constexpr (std::is_integral_v<logical<S>> && !std::is_same_v<logical<S>, bool>)
         {
            std::string text;
            if constexpr (gd::is_view_v<U>)
               text = std::to_string(s.get());
            else
               text = std::to_string(s);
            return emit_value(c, text, 0, 0, r);
         }
         else if constexpr (gd::is_view_v<U>)
         {
            const std::string text{s.view_()};
            return emit_value(c, text, 0, 0, r);
         }
         else
            return emit_value(c, s, 0, 0, r);
      }

      // ... from its stored bytes: the value is decoded (an id is not its
      // stored bytes).
      template <typename M, typename Fmt>
      bool emit_stored_id(context& c, const stored<M, Fmt>& s, record_state& r)
      {
         if constexpr (std::is_same_v<Fmt, ::psio::pssz> && decodable_leaf<M>)
         {
            if (!::psio::validate_pssz<M>(s.bytes).ok())
               return c.fail(stored_row);
            const M value = ::psio::from_pssz<M>(::psio::trusted{s.bytes});
            return emit_id(c, value, r);
         }
         else
         {
            ::psio::view<M, Fmt, ::psio::storage::const_borrow> v{s.bytes};
            return guarded(c, [&] { return emit_id(c, v, r); });
         }
      }

      using emit_fn = bool (*)(context&, const void*, std::uint16_t, std::uint32_t&, record_state&);

      template <typename T, typename Src>
      bool emit_set(context& c, Src& source, std::uint32_t b, std::uint32_t e)
      {
         std::vector<char>& out = *c.out;
         if (out.size() > c.lim.max_response_bytes)
            return c.fail(too_large);
         const set_info    si        = c.info[b];
         const std::size_t header    = out.size();
         const std::size_t slot_base = c.slots.size();
         out.resize(header + si.w + si.fixed);
         record_state r{header + si.w, header + si.w, header + si.w, out.size(), si.w};
         for (std::uint32_t at = b; at < e;)
         {
            const std::uint16_t u = c.unit(at);
            c.path.push_back(at++);
            if ((u & 0x0FFF) == TYPENAME)
            {
               const std::string_view name = gd::object_name<T>();
               if (!emit_value(c, name, at, at, r))
                  return false;
            }
            else if (!emitters<T, Src>::table[u & 0x0FFF](c, &source, u, at, r))
               return false;
            c.path.pop_back();
            // Whatever the field wrote: a value of any kind and size.
            if (out.size() > c.lim.max_response_bytes)
               return c.fail(too_large);
         }
         if (r.keep_at != r.at)
         {
            // Trailing absent optionals are not written (docs/pssz-spec.md
            // 7.2): drop their slots and selector bytes, and move the
            // offsets that remain.
            const std::size_t cut = r.at - r.keep_at;
            out.resize(r.keep_out);
            std::memmove(out.data() + r.keep_at, out.data() + r.at, out.size() - r.at);
            out.resize(out.size() - cut);
            for (std::size_t i = slot_base; i < c.slots.size(); ++i)
               if (c.slots[i] < r.keep_at)
               {
                  std::uint64_t offset = 0;
                  std::memcpy(&offset, out.data() + c.slots[i], r.w);
                  put_width(out.data() + c.slots[i], offset - cut, r.w);
               }
         }
         c.slots.resize(slot_base);
         put_width(out.data() + header, r.keep_at - r.fixed_start, si.w);
         return true;
      }

      // ── Arguments ───────────────────────────────────────────────────
      struct arguments
      {
         std::uint32_t given = 0;
         std::uint8_t  src[32]{}, small[32]{};
         // Where a value is: in the heap, or past it in the request's values.
         std::uint32_t heap[32]{};
         // Why a parameter of this call has no usable value.
         const char*   bad = nullptr;
      };

      inline std::uint32_t begin_call(const context& c, std::uint16_t u, std::uint32_t& at, arguments& args)
      {
         const std::uint32_t length = (u & SET) ? c.unit(at++) : 0;
         if (u & ARGS)
            for (;;)
            {
               const std::uint16_t a     = c.unit(at++);
               const unsigned      param = (a >> 10) & 31;
               unsigned            src   = (a >> 8) & 3;
               if (src == PARAMETER)
               {
                  // The argument is what the request gives the parameter: a
                  // value read as one in the heap is, null, or not given.
                  const given_value given = parameter(c, static_cast<std::uint8_t>(a));
                  if (given.kind == given_value::at)
                  {
                     src              = 1;
                     args.heap[param] = given.from;
                  }
                  else if (given.kind == given_value::null)
                     src = 2;
                  else if (given.kind == given_value::bad && !args.bad)
                     args.bad = given.why;
               }
               else if (src == 1)
                  args.heap[param] = c.unit(at++);
               if (src != PARAMETER)
               {
                  args.given |= 1u << param;
                  args.src[param]   = static_cast<std::uint8_t>(src);
                  args.small[param] = static_cast<std::uint8_t>(a);
               }
               if (a & 0x8000)
                  break;
            }
         return length;
      }

      // Whether `P` is, on the wire, one signed byte: a signed 8-bit
      // integer, an enum over one, or a record of just that.
      template <typename P>
      constexpr bool immediate_is_signed_byte() noexcept
      {
         if constexpr (std::is_enum_v<P>)
            return sizeof(P) == 1 && std::is_signed_v<std::underlying_type_t<P>>;
         else if constexpr (std::is_integral_v<P>)
            return sizeof(P) == 1 && std::is_signed_v<P> && !std::is_same_v<P, bool>;
         else if constexpr (Reflected<P>)
         {
            if constexpr (reflect<P>::member_count == 1)
               return immediate_is_signed_byte<
                   std::remove_cvref_t<decltype(std::declval<P&>().*reflect<P>::template member_pointer<0>)>>();
            else
               return false;
         }
         else
            return false;
      }

      // Whether every string in an argument's value is text. A GraphQL
      // String is; `std::string` holds any bytes, so those of a request are
      // looked at (a scan for a byte outside ASCII, and only then the check).
      inline bool string_is_text(std::string_view text)
      {
         bool ascii = true;
         for (const char ch : text)
            ascii = ascii && static_cast<unsigned char>(ch) < 0x80;
         if (ascii)
            return true;
         std::string    scratch;
         gd::ji::writer w{scratch, "ijson", false};
         gd::ji::write_string(w, text, true);
         return w.err.empty();
      }
      // What validation of the bytes does not ask of a decoded argument:
      // that its strings are text, and that a value of an enum with names
      // (PSIO_REFLECT_ENUM) is one of the named ones. PSSZ has an enum as its
      // integer; an argument is a value the schema has a name for, as the
      // Rust library's enums are, or the request is refused.
      template <typename P>
      bool arg_is_value(const P& value)
      {
         if constexpr (std::is_enum_v<P>)
         {
            if constexpr (ReflectedEnum<P>)
               return reflect_enum<P>::name_of(value).has_value();
            else
               return true;
         }
         else if constexpr (gd::is_bytes_v<P> || std::is_arithmetic_v<P>)
            return true;
         else if constexpr (gd::is_string_v<P>)
         {
            // (psio::utf8_string keeps its text in a std::string.)
            if constexpr (requires { value.storage(); })
               return string_is_text(std::string_view{value.storage()});
            else
               return string_is_text(std::string_view{value});
         }
         else if constexpr (gd::ji::is_std_optional<P>::value)
            return !value || arg_is_value(*value);
         else if constexpr (requires { std::begin(value); std::end(value); })
         {
            for (const auto& item : value)
               if (!arg_is_value(item))
                  return false;
            return true;
         }
         else if constexpr (Reflected<P>)
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               return (arg_is_value(value.*reflect<P>::template member_pointer<Is>) && ...);
            }(std::make_index_sequence<reflect<P>::member_count>{});
         else
            return true;
      }

      template <typename P>
      bool decode_arg(context& c, const arguments& args, std::size_t index, P& out)
      {
         // Bit 8 of `index`: the argument is known to be given (the inner value of an optional).
         if (args.bad)
            return c.fail(args.bad);
         const bool given = (index & 0x100) || ((args.given >> (index & 0xFF)) & 1);
         if constexpr (gd::ji::is_std_optional<P>::value)
         {
            if (!given || args.src[index] == 2)
            {
               out.reset();
               return true;
            }
            return decode_arg(c, args, index | 0x100, out.emplace());
         }
         else
         {
            const std::size_t at = index & 0xFF;
            if (!given)
               return c.fail("a required argument is missing");
            if (args.src[at] == 2)
               return c.fail("null for an argument that is not optional");
            std::span<const char> bytes;
            char                  immediate[8]{};
            if (args.src[at] == 0)
            {
               if constexpr (std::is_floating_point_v<P> || std::is_same_v<P, bool>)
                  return c.fail("an immediate for an argument that is not an integer");
               else if constexpr (pz::is_fixed_v<P>)
               {
                  if (pz::fixed_size_of<P>() == 0 || pz::fixed_size_of<P>() > 8)
                     return c.fail("an immediate for an argument that is not an integer");
                  // The immediate is the integer 0..255 itself, not a byte
                  // of the encoding: 128..255 is no value of a signed
                  // 8-bit type.
                  if constexpr (immediate_is_signed_byte<P>())
                     if (args.small[at] > 127)
                        return c.fail("an integer argument out of range");
                  immediate[0] = static_cast<char>(args.small[at]);
                  bytes        = {immediate, pz::fixed_size_of<P>()};
               }
               else
                  return c.fail("an immediate for an argument that is not an integer");
            }
            else
            {
               std::size_t       from = args.heap[at], size = 0;
               if constexpr (pz::is_fixed_v<P>)
                  size = pz::fixed_size_of<P>();
               else
               {
                  const std::uint8_t* count = c.value_bytes(from, 2);
                  if (!count)
                     return c.fail("an argument value outside the heap");
                  size = count[0] | (count[1] << 8);
                  from += 2;
               }
               const std::uint8_t* value = c.value_bytes(from, size);
               if (!value)
                  return c.fail("an argument value outside the heap");
               bytes = {reinterpret_cast<const char*>(value), size};
            }
            // Exactly a value of the type: one with members the type does
            // not have is not passed on with them dropped.
            bool has_unknown = false;
            if (!::psio::validate_pssz_compatible<P>(::psio::pssz{}, bytes, has_unknown).ok())
               return c.fail(not_valid);
            out = ::psio::from_pssz<P>(::psio::trusted{bytes});
            // What is there must be a value before what is not known is
            // remarked on: one reason for one request, whichever service.
            if (!arg_is_value(out))
               return c.fail(not_valid);
            if (has_unknown)
               return c.fail(unknown_members);
            return true;
         }
      }

      // The integer width of argument `want`, counting from `at` through the
      // parameter type `P` as decode_param does.
      template <typename P>
      constexpr void page_int_in(std::size_t& at, std::size_t want, page_int& out) noexcept
      {
         using V = std::remove_cvref_t<P>;
         if constexpr (gd::is_context_param_v<P&> || std::is_same_v<V, gd::context_slot>)
            return;
         else if constexpr (::psio::graphql::argument_group<V>)
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               (([&] {
                   if constexpr (!gd::object_def<V>::template meta<Is>().hidden)
                      page_int_in<typename reflect<V>::template member_type<Is>>(at, want, out);
                }()),
                ...);
            }(std::make_index_sequence<reflect<V>::member_count>{});
         else
         {
            if (at++ != want)
               return;
            if constexpr (gd::ji::is_std_optional<V>::value)
            {
               using Inner = typename V::value_type;
               if constexpr (std::is_integral_v<Inner> && !std::is_same_v<Inner, bool> && sizeof(Inner) <= 4)
                  out = {static_cast<std::uint8_t>(sizeof(Inner)), std::is_signed_v<Inner>};
            }
            else if constexpr (std::is_integral_v<V> && !std::is_same_v<V, bool> && sizeof(V) <= 4)
               out = {static_cast<std::uint8_t>(sizeof(V)), std::is_signed_v<V>};
         }
      }

      // A parameter: one argument, or an argument group's members in order.
      template <typename P>
      bool decode_param(context& c, const arguments& args, std::size_t& at, P& out)
      {
         if constexpr (::psio::graphql::argument_group<P>)
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               // A hidden member is no argument: it has no index.
               return ([&] {
                  if constexpr (gd::object_def<P>::template meta<Is>().hidden)
                     return true;
                  else
                     return decode_param(c, args, at, out.*reflect<P>::template member_pointer<Is>);
               }() && ...);
            }(std::make_index_sequence<reflect<P>::member_count>{});
         else
            return decode_arg(c, args, at++, out);
      }

      // ── Handlers ────────────────────────────────────────────────────
      template <typename T, std::size_t I>
      using value_t = typename gd::slot_value<T, I>::type;

      // Whether this back end can serve a slot: visible, and of a type it writes.
      template <typename V>
      constexpr bool writable() noexcept
      {
         if constexpr (std::is_void_v<V>)
            return true;
         else
         {
            using L = logical<V>;
            switch (gd::shape_of<L>())
            {
               case gd::shape::leaf: return true;
               case gd::shape::nullable:
                  if constexpr (gd::shape_of<L>() == gd::shape::nullable)
                     return writable<typename gd::nullable_inner<L>::type>();
                  else
                     return false;
               case gd::shape::result:
                  if constexpr (gd::shape_of<L>() == gd::shape::result)
                     return writable<std::remove_cvref_t<decltype(*std::declval<const L&>())>>();
                  else
                     return false;
               case gd::shape::list:
                  if constexpr (gd::shape_of<L>() == gd::shape::list)
                     return writable<gd::element_source_t<L>>();
                  else
                     return false;
               case gd::shape::tuple_list:
                  if constexpr (gd::shape_of<L>() == gd::shape::tuple_list)
                     return writable<std::tuple_element_t<0, L>>();
                  else
                     return false;
               case gd::shape::union_: return true;
               // A reflected record, or a tuple of several types (`Tuple_A_B`:
               // each element a field, served when its own type is).
               case gd::shape::object: return true;
               default: return false;
            }
         }
      }

      template <typename T, bool Mutation, std::size_t I>
      struct slot
      {
         using def                             = gd::object_def<T>;
         static constexpr bool          method = def::template is_method<I>;
         static constexpr bool          served = gd::slot_visible<T, Mutation, I>() && writable<value_t<T, I>>();
         static constexpr std::uint64_t signature = [] {
            if constexpr (!gd::slot_visible<T, Mutation, I>())
               return std::uint64_t{0};
            else if constexpr (std::is_void_v<value_t<T, I>>)
               return field_signature(gd::make_field<T, Mutation, I>());
            else
               return fold(field_signature(gd::make_field<T, Mutation, I>()), wire_signature<value_t<T, I>>());
         }();
         static constexpr std::size_t params = method ? gd::slot_args<T, I>::count : 0;

         static bool scan(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth, field_scan& fs)
         {
            constexpr field_desc described = gd::make_field<T, Mutation, I>();
            constexpr field_cost cost{described.cost, described.first_arg, described.last_arg,
                                      page_int_of(described.first_arg), page_int_of(described.last_arg)};
            const std::uint32_t  start = at;
            bool                 ok    = false;
            if constexpr (std::is_void_v<value_t<T, I>>)
               ok = scan_field<bool>(c, u, at, e, depth, fs, params, signature, cost);
            else if constexpr (def::template meta<I>().is_id)
               ok = scan_field<std::optional<std::string>>(c, u, at, e, depth, fs, params, signature, cost);
            else
               ok = scan_field<value_t<T, I>>(c, u, at, e, depth, fs, params, signature, cost);
            if constexpr (method)
            {
               // The arguments are read here as they will be when the field
               // is run, so that a request is refused for one of them before
               // anything is run: a mutation is all of its fields or none.
               if (ok && !c.bad_argument)
               {
                  arguments     args;
                  std::uint32_t from = start;
                  begin_call(c, u, from, args);
                  if (!check_args(c, args))
                  {
                     c.bad_argument = c.invalid ? c.invalid : "an argument value that is not valid";
                     c.invalid      = nullptr;
                  }
               }
            }
            return ok;
         }

         // How argument `index` (as the units number them: argument groups
         // spread into their members, context parameters not counted) is
         // read when it is a page size: its integer width.
         static constexpr page_int page_int_of(std::int8_t index) noexcept
         {
            page_int out;
            if (index < 0)
               return out;
            using Args = typename gd::slot_types<T, I>::args;
            std::size_t at = 0;
            [&]<std::size_t... Ks>(std::index_sequence<Ks...>) {
               (page_int_in<gd::arg_storage_t<std::tuple_element_t<Ks, Args>>>(at, static_cast<std::size_t>(index), out),
                ...);
            }(std::make_index_sequence<std::tuple_size_v<Args>>{});
            if constexpr (gd::slot_value<T, I>::deferred)
               page_int_in<gd::deferred_args_t<typename gd::slot_types<T, I>::result>>(
                  at, static_cast<std::size_t>(index), out);
            return out;
         }

         // Reads every argument and keeps none.
         static bool check_args(context& c, const arguments& args)
         {
            using Args = typename gd::slot_types<T, I>::args;
            return [&]<std::size_t... Ks>(std::index_sequence<Ks...>) {
               std::tuple<gd::arg_storage_t<std::tuple_element_t<Ks, Args>>...> storage{};
               std::size_t at = 0;
               const auto decode = [&](auto& parameter) {
                  if constexpr (gd::is_context_param_v<decltype(parameter)> ||
                                std::is_same_v<std::remove_cvref_t<decltype(parameter)>, gd::context_slot>)
                     return true;
                  else
                     return decode_param(c, args, at, parameter);
               };
               if (!(decode(std::get<Ks>(storage)) && ...))
                  return false;
               if constexpr (gd::slot_value<T, I>::deferred)
               {
                  using R = typename gd::slot_types<T, I>::result;
                  gd::deferred_args_t<R> extra{};
                  if (!decode_param(c, args, at, extra))
                     return false;
               }
               return true;
            }(std::make_index_sequence<std::tuple_size_v<Args>>{});
         }

         template <typename Src>
         static bool emit(context& c, const void* source, std::uint16_t u, std::uint32_t& at, record_state& r)
         {
            arguments           args;
            const std::uint32_t length = begin_call(c, u, at, args);
            const std::uint32_t b      = at;
            at += length;
            Src& src = *static_cast<Src*>(const_cast<void*>(source));
            if constexpr (is_placed_v<std::remove_cv_t<Src>>)
            {
               if constexpr (!method)
               {
                  const auto value = member_of<T, I>(src);
                  if constexpr (def::template meta<I>().is_id)
                     return emit_stored_id(c, value, r);
                  else
                     return emit_value(c, value, b, b + length, r);
               }
               else
               {
                  // A method needs the object: the row is decoded.
                  if (!::psio::validate_pssz<T>(src.bytes).ok())
                     return c.fail(stored_row);
                  const T object = ::psio::from_pssz<T>(::psio::trusted{src.bytes});
                  return invoke(c, object, args, b, b + length, r);
               }
            }
            else if constexpr (!method)
            {
               auto&& value = def::template get<I>(src);
               if constexpr (def::template meta<I>().is_id)
                  return emit_id(c, value, r);
               else
                  return emit_value(c, value, b, b + length, r);
            }
            else if constexpr (gd::is_view_v<std::remove_cv_t<Src>>)
            {
               // A method needs the object: the row is decoded.
               const T object = src.unpack();
               return invoke(c, object, args, b, b + length, r);
            }
            else
               return invoke(c, src, args, b, b + length, r);
         }

         template <typename Obj>
         static bool invoke(context& c, Obj& object, const arguments& args, std::uint32_t b, std::uint32_t e,
                            record_state& r)
         {
            using Args = typename gd::slot_types<T, I>::args;
            return [&]<std::size_t... Ks>(std::index_sequence<Ks...>) {
               std::tuple<gd::arg_storage_t<std::tuple_element_t<Ks, Args>>...> storage{};
               std::size_t at = 0;
               const auto decode = [&](auto& parameter) {
                  if constexpr (gd::is_context_param_v<decltype(parameter)> ||
                                std::is_same_v<std::remove_cvref_t<decltype(parameter)>, gd::context_slot>)
                     return true;
                  else
                     return decode_param(c, args, at, parameter);
               };
               if (!(decode(std::get<Ks>(storage)) && ...))
                  return false;
               const auto call = [&]() -> decltype(auto) {
                  constexpr auto pointer = def::template pointer<I>;
                  const auto pass = [&]<std::size_t K>(std::in_place_index_t<K>) -> decltype(auto) {
                     using A = std::tuple_element_t<K, Args>;
                     if constexpr (gd::is_context_param_v<A>)
                        return static_cast<::psio::graphql::context&>(c);
                     else
                        return static_cast<A&&>(std::get<K>(storage));
                  };
                  if constexpr (gd::slot_types<T, I>::is_static)
                     return pointer(pass(std::in_place_index<Ks>)...);
                  else
                     return (object.*pointer)(pass(std::in_place_index<Ks>)...);
               };
               if constexpr (gd::slot_value<T, I>::deferred)
               {
                  // The result is completed by arguments of its own.
                  using R = typename gd::slot_types<T, I>::result;
                  gd::deferred_args_t<R> extra{};
                  if (!decode_param(c, args, at, extra))
                     return false;
                  auto&& value = gd::resolve_deferred(static_cast<::psio::graphql::context&>(c), call(), extra);
                  return emit_value(c, value, b, e, r);
               }
               else if constexpr (std::is_void_v<value_t<T, I>>)
               {
                  call();
                  const bool done = true;
                  return emit_value(c, done, b, e, r);
               }
               else
               {
                  auto&& value = call();
                  if constexpr (def::template meta<I>().is_id)
                     return emit_id(c, value, r);
                  else
                     return emit_value(c, value, b, e, r);
               }
            }(std::make_index_sequence<std::tuple_size_v<Args>>{});
         }
      };

      // A record without members or methods has one field, `_`: true.
      inline bool scan_placeholder(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth,
                                   field_scan& fs)
      {
         return scan_field<bool>(c, u, at, e, depth, fs, 0, text_signature(signature_start, "_"));
      }
      inline bool emit_placeholder(context& c, const void*, std::uint16_t, std::uint32_t& at, record_state& r)
      {
         const bool yes = true;
         return emit_value(c, yes, at, at, r);
      }

      template <typename T, bool Mutation>
      struct tables
      {
         using def                              = gd::object_def<T>;
         static constexpr std::size_t size      = def::slot_count == 0 ? 1 : gd::flat_slot_count<T>();

         template <std::size_t I>
         static constexpr void fill(std::array<scan_fn, size>& out)
         {
            const std::size_t base = gd::slot_base<T, I>();
            if constexpr (def::template is_flat<I>)
            {
               using M = typename gd::flat_member<T, I>::type;
               for (std::size_t k = 0; k < tables<M, false>::size; ++k)
                  out[base + k] = tables<M, false>::scan[k];
            }
            else if constexpr (slot<T, Mutation, I>::served)
               out[base] = &slot<T, Mutation, I>::scan;
         }
         static constexpr std::array<scan_fn, size> scan = [] {
            std::array<scan_fn, size> out{};
            if constexpr (def::slot_count == 0)
               out[0] = &scan_placeholder;
            else
               [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                  (fill<Is>(out), ...);
               }(std::make_index_sequence<def::slot_count>{});
            return out;
         }();
      };

      template <typename T, typename Src>
      struct emitters
      {
         using def                           = gd::object_def<T>;
         static constexpr bool by_view       = gd::is_view_v<std::remove_cv_t<Src>>;
         static constexpr bool mutation      = !by_view && !std::is_const_v<Src>;
         static constexpr std::size_t size   = tables<T, mutation>::size;

         // A flattened member's slot: the member, then its own handler.
         template <std::size_t I, std::size_t K>
         static bool flat(context& c, const void* source, std::uint16_t u, std::uint32_t& at, record_state& r)
         {
            using M   = typename gd::flat_member<T, I>::type;
            Src&  src = *static_cast<Src*>(const_cast<void*>(source));
            if constexpr (is_placed_v<std::remove_cv_t<Src>>)
            {
               using MT          = member_t<T, I>;
               using MF          = member_format_t<T, I>;
               const auto member = member_of<T, I>(src);
               if constexpr (kind_of<MT, MF>() == stored_kind::record)
               {
                  placed<MT> row;
                  if (!place(row, member.bytes))
                     return c.fail(stored_row);
                  return emitters<M, const placed<MT>>::table[K](c, &row, u, at, r);
               }
               else
               {
                  using V = ::psio::view<MT, MF, ::psio::storage::const_borrow>;
                  const V inner{member.bytes};
                  return guarded(c, [&] { return emitters<M, const V>::table[K](c, &inner, u, at, r); });
               }
            }
            else
            {
               auto&& member = def::template get<I>(src);
               using U       = std::remove_cvref_t<decltype(member)>;
               if constexpr (gd::is_view_v<U>)
                  return emitters<M, const U>::table[K](c, &member, u, at, r);
               else
                  return emitters<M, const M>::table[K](c, &member, u, at, r);
            }
         }
         template <std::size_t I>
         static constexpr void fill(std::array<emit_fn, size>& out)
         {
            const std::size_t base = gd::slot_base<T, I>();
            if constexpr (def::template is_flat<I>)
               [&]<std::size_t... Ks>(std::index_sequence<Ks...>) {
                  ((out[base + Ks] = &flat<I, Ks>), ...);
               }(std::make_index_sequence<gd::slot_width<T, I>()>{});
            else if constexpr (slot<T, mutation, I>::served)
               out[base] = &slot<T, mutation, I>::template emit<Src>;
         }
         static constexpr std::array<emit_fn, size> table = [] {
            std::array<emit_fn, size> out{};
            if constexpr (def::slot_count == 0)
               out[0] = &emit_placeholder;
            else
               [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                  (fill<Is>(out), ...);
               }(std::make_index_sequence<def::slot_count>{});
            return out;
         }();
      };

      // ── The published schema ────────────────────────────────────────
      struct registry
      {
         ::psio::SchemaBuilder               builder;
         std::vector<object_type>            objects;
         std::vector<union_type>             unions;
         std::map<std::string, std::uint32_t> object_names, union_names;
      };

      inline std::string type_text(const type_ref& t, unsigned level = 0)
      {
         // Without the outer `!`.
         std::string out;
         if (level < t.depth)
         {
            out = "[" + type_text(t, level + 1);
            if (t.is_nonnull(level + 1))
               out += '!';
            out += ']';
         }
         else
            out = std::string{t.named->name};
         return out;
      }

      template <typename V>
      field_type publish_type(registry& reg, bool is_id = false);
      template <typename T, bool Mutation>
      std::uint32_t publish_object(registry& reg);

      template <typename P>
      void publish_args(registry& reg, const arg_desc*& described, std::vector<argument>& out)
      {
         if constexpr (gd::is_context_param_v<P> || std::is_same_v<P, gd::context_slot>)
            return;
         else if constexpr (::psio::graphql::argument_group<P>)
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               (publish_args<typename reflect<P>::template member_type<Is>>(reg, described, out), ...);
            }(std::make_index_sequence<reflect<P>::member_count>{});
         else
         {
            const arg_desc& a = *described++;
            argument        arg;
            arg.name      = std::string{a.name};
            arg.type_name = type_text(a.type);
            if constexpr (gd::ji::is_std_optional<P>::value)
            {
               arg.optional = true;
               arg.type     = reg.builder.template insert<typename P::value_type>();
            }
            else
               arg.type = reg.builder.template insert<P>();
            out.push_back(std::move(arg));
         }
      }

      template <typename T, bool Mutation>
      void publish_slots(registry& reg, std::vector<std::optional<field>>& out, std::size_t base)
      {
         using def = gd::object_def<T>;
         if constexpr (def::slot_count == 0)
         {
            field f;
            f.name      = "_";
            f.type      = publish_type<bool>(reg);
            f.signature = text_signature(signature_start, "_");
            out[base]   = std::move(f);
         }
         else
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               const auto one = [&]<std::size_t I>(std::in_place_index_t<I>) {
                  const std::size_t at = base + gd::slot_base<T, I>();
                  if constexpr (def::template is_flat<I>)
                     publish_slots<typename gd::flat_member<T, I>::type, false>(reg, out, at);
                  else if constexpr (slot<T, Mutation, I>::served)
                  {
                     constexpr field_desc described = gd::make_field<T, Mutation, I>();
                     field                f;
                     f.name      = std::string{described.name};
                     f.signature = slot<T, Mutation, I>::signature;
                     if constexpr (std::is_void_v<value_t<T, I>>)
                        f.type = publish_type<bool>(reg);
                     else
                        f.type = publish_type<value_t<T, I>>(reg, def::template meta<I>().is_id);
                     if constexpr (def::template is_method<I>)
                     {
                        const arg_desc* next = described.args;
                        using Args           = typename gd::slot_types<T, I>::args;
                        [&]<std::size_t... Ks>(std::index_sequence<Ks...>) {
                           (publish_args<std::remove_cvref_t<std::tuple_element_t<Ks, Args>>>(reg, next, f.args), ...);
                        }(std::make_index_sequence<std::tuple_size_v<Args>>{});
                        if constexpr (gd::slot_value<T, I>::deferred)
                           publish_args<gd::deferred_args_t<typename gd::slot_types<T, I>::result>>(reg, next, f.args);
                     }
                     out[at] = std::move(f);
                  }
               };
               (one(std::in_place_index<Is>), ...);
            }(std::make_index_sequence<def::slot_count>{});
      }

      template <typename T, bool Mutation>
      std::uint32_t publish_object(registry& reg)
      {
         const std::string name{Mutation ? gd::object_type<T, true>::value.name : gd::object_name<T>()};
         if (auto found = reg.object_names.find(name); found != reg.object_names.end())
            return found->second;
         // Reserve the index first: a type may hold itself through a list.
         const auto index = static_cast<std::uint32_t>(reg.objects.size());
         reg.object_names.emplace(name, index);
         reg.objects.push_back({name, {}});
         std::vector<std::optional<field>> slots(tables<T, Mutation>::size);
         publish_slots<T, Mutation>(reg, slots, 0);
         reg.objects[index].slots = std::move(slots);
         return index;
      }

      template <typename V>
      field_type publish_type(registry& reg, bool is_id)
      {
         using L = logical<V>;
         if constexpr (shape_v<V> == gd::shape::leaf)
         {
            if (is_id)
               return {leaf_type{"ID", reg.builder.template insert<std::string>()}};
            return {leaf_type{std::string{gd::named_type_name<L>()}, reg.builder.template insert<wire_t<V>>()}};
         }
         else if constexpr (shape_v<V> == gd::shape::nullable)
            return {option_of{publish_type<nullable_inner_t<V>>(reg, is_id)}};
         else if constexpr (shape_v<V> == gd::shape::result)
            return {option_of{publish_type<result_inner_t<V>>(reg, is_id)}};
         else if constexpr (shape_v<V> == gd::shape::union_)
         {
            const std::string name{gd::named_type_name<L>()};
            if (auto found = reg.union_names.find(name); found != reg.union_names.end())
               return {union_ref{found->second}};
            const auto index = static_cast<std::uint32_t>(reg.unions.size());
            reg.union_names.emplace(name, index);
            reg.unions.push_back({name, {}});
            std::vector<std::uint32_t> members;
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               (members.push_back(publish_object<std::variant_alternative_t<Is, L>, false>(reg)), ...);
            }(std::make_index_sequence<std::variant_size_v<L>>{});
            reg.unions[index].members = std::move(members);
            return {union_ref{index}};
         }
         else if constexpr (shape_v<V> == gd::shape::tuple_list)
            return {list_of{publish_type<std::tuple_element_t<0, L>>(reg)}};
         else if constexpr (shape_v<V> == gd::shape::object)
            return {object_ref{publish_object<L, false>(reg)}};
         else
            return {list_of{publish_type<element_t<V>>(reg)}};
      }

      // ── One request ─────────────────────────────────────────────────
      inline bool open(context& c, std::span<const char> query, const limits& lim)
      {
         const auto* d = reinterpret_cast<const std::uint8_t*>(query.data());
         if (query.size() < 8 || d[0] != 'p' || d[1] != 1 || d[2] > 1)
            return c.fail("not a pql query");
         c.operation = d[2];
         c.n_params  = d[3];
         c.n_units   = static_cast<std::uint32_t>(d[4] | (d[5] << 8));
         c.n_heap    = static_cast<std::uint32_t>(d[6] | (d[7] << 8));
         const std::size_t units_end = 8 + 2 * std::size_t{c.n_units};
         const std::size_t heap_at   = units_end + 4 * std::size_t{c.n_params};
         const std::size_t query_end = heap_at + c.n_heap;
         // Without parameters nothing follows the heap; with them, the
         // request's values do.
         if (c.n_params == 0 ? query.size() != query_end : query.size() < query_end)
            return c.fail("the size does not match the header");
         if (c.n_units > lim.max_units)
            return c.fail("the query is larger than this service allows");
         c.params = d + units_end;
         if (c.n_params != 0)
         {
            const std::size_t   n_values = query.size() - query_end;
            const std::uint8_t* values   = d + query_end;
            if (n_values < 2 + 2 * std::size_t{c.n_params})
               return c.fail("the parameter values are cut short");
            if (n_values > max_value_bytes)
               return c.fail("the parameter values are larger than a request can carry");
            if (static_cast<std::uint32_t>(values[0] | (values[1] << 8)) != c.n_params)
               return c.fail("the request does not give one value per parameter");
            for (std::uint32_t i = 0; i < c.n_params; ++i)
            {
               const std::uint8_t* entry       = c.params + 4 * std::size_t{i};
               const std::uint32_t flags       = static_cast<std::uint32_t>(entry[0] | (entry[1] << 8));
               const std::uint32_t fallback    = static_cast<std::uint32_t>(entry[2] | (entry[3] << 8));
               const bool          has_default = (flags & PARAM_DEFAULT) != 0;
               if ((flags & ~std::uint32_t{PARAM_REQUIRED | PARAM_DEFAULT}) != 0 || (!has_default && fallback != 0) ||
                   fallback > c.n_heap)
                  return c.fail("a parameter the service cannot read");
            }
            c.n_values = static_cast<std::uint32_t>(n_values);
         }
         c.lim   = lim;
         c.units = d + 8;
         c.heap  = d + heap_at;
         c.info.assign(c.n_units, {});
         return true;
      }

      // Runs `query` against `root`. On false, c.invalid says why and `out`
      // is as it was.
      template <typename Root, bool Mutation, typename Src>
      bool run(context& c, std::span<const char> query, Src& root, const std::uint64_t* signature,
               const limits& lim, std::uint8_t operation, std::vector<char>& out)
      {
         if (!open(c, query, lim))
            return false;
         if (c.operation != operation)
            return c.fail(operation == 0 ? "a mutation was sent where a query is expected"
                                         : "a query was sent where a mutation is expected");
         std::optional<std::uint64_t> bound;
         if (!scan_set_of<Root, Mutation>(c, 0, c.n_units, 0, bound))
         {
            // A query that says what it expects and does not fit the fields
            // here was compiled for other definitions of them.
            // (Not a limit, nor units no compiler writes whatever it
            // compiled for: those are not a matter of definitions.)
            if (signature && std::string_view{c.invalid} != too_deep && std::string_view{c.invalid} != argument_order)
               c.invalid = other_fields;
            return false;
         }
         // The signature first: a client whose query is for other
         // definitions must learn that before anything else it could be told.
         if (signature && *signature != c.signature)
            return c.fail(other_fields);
         if (lim.max_complexity && c.cost > *lim.max_complexity)
            return c.fail(too_costly);
         if (c.bad_argument)
            return c.fail(c.bad_argument);
         const std::size_t start = out.size();
         c.out                   = &out;
         if (!emit_set<Root, Src>(c, root, 0, c.n_units))
         {
            out.resize(start);
            if (!c.bubbling)
               return false;
            // Nothing nullable between the failed field and the root: the
            // whole of `data` is null (no data bytes at all).
            c.bubbling  = false;
            c.root_null = true;
         }
         if (out.size() - start > c.lim.max_response_bytes)
         {
            out.resize(start);
            return c.fail(too_large);
         }
         return true;
      }

      template <typename Run>
      std::vector<char> envelope(context& c, Run&& run)
      {
         std::vector<char> out(5, 0);
         if (!run(out))
         {
            if (std::string_view{c.invalid} == other_fields)
               return {char{2}};
            std::vector<char> refused{char{1}};
            const std::string_view why = c.invalid ? c.invalid : "the query was refused";
            refused.insert(refused.end(), why.begin(), why.end());
            return refused;
         }
         const auto data = static_cast<std::uint32_t>(out.size() - 5);
         std::memcpy(out.data() + 1, &data, 4);
         ::psio::to_pssz(c.errors, out);
         // The limit is on the whole answer: the data and the field errors.
         if (out.size() - 5 > c.lim.max_response_bytes)
         {
            std::vector<char> refused{char{1}};
            const std::string_view why = too_large;
            refused.insert(refused.end(), why.begin(), why.end());
            return refused;
         }
         return out;
      }
   }  // namespace detail

   // The pql side of a service whose query root is `Query` (and whose
   // mutation root is `Mutation`).
   template <typename Query, typename Mutation = void>
   struct service
   {
      static constexpr bool has_mutation = !std::is_void_v<Mutation>;

      // The schema a client compiles against and reads answers with.
      static published_schema schema()
      {
         detail::registry reg;
         published_schema out;
         out.query = detail::publish_object<Query, false>(reg);
         if constexpr (has_mutation)
            out.mutation = detail::publish_object<Mutation, true>(reg);
         out.string  = reg.builder.template insert<std::string>();
         out.objects = std::move(reg.objects);
         out.unions  = std::move(reg.unions);
         out.ir      = std::move(reg.builder).build();
         return out;
      }
      static std::vector<char> schema_bytes() { return ::psio::to_pssz(schema()); }

      // Runs the query `pql` (no signature, no envelope): the PSSZ data is
      // appended to `out` and the field errors to `errors`. nullptr: done;
      // otherwise why the query was refused.
      static const char* execute(const Query& root, std::span<const char> pql, std::vector<char>& out,
                                 std::vector<field_error>& errors, const limits& lim = {})
      {
         detail::context c;
         const bool      ok = detail::run<Query, false, const Query>(c, pql, root, nullptr, lim, 0, out);
         errors             = std::move(c.errors);
         return ok ? nullptr : c.invalid;
      }

      // Answers one request body (`POST /pql`).
      static std::vector<char> answer(const Query& root, std::span<const char> body, const limits& lim = {})
      {
         return respond(body, lim, [&](detail::context& c, std::span<const char> pql, const std::uint64_t* sig,
                                       std::vector<char>& out) {
            return detail::run<Query, false, const Query>(c, pql, root, sig, lim, 0, out);
         });
      }
      // ... of a service with a mutation root: the query or the mutation is
      // run, by what the request says it is.
      template <typename M = Mutation>
         requires(!std::is_void_v<M> && std::is_same_v<M, Mutation>)
      static std::vector<char> answer(const Query& root, M& mutation, std::span<const char> body,
                                      const limits& lim = {})
      {
         return respond(body, lim, [&](detail::context& c, std::span<const char> pql, const std::uint64_t* sig,
                                       std::vector<char>& out) {
            if (pql.size() > 2 && pql[2] == 1)
               return detail::run<M, true, M>(c, pql, mutation, sig, lim, 1, out);
            return detail::run<Query, false, const Query>(c, pql, root, sig, lim, 0, out);
         });
      }

     private:
      template <typename Run>
      static std::vector<char> respond(std::span<const char> body, const limits&, Run&& run)
      {
         detail::context c;
         if (body.size() < 8)
         {
            c.invalid = "not a pql request";
            return detail::envelope(c, [](std::vector<char>&) { return false; });
         }
         std::uint64_t signature = 0;
         std::memcpy(&signature, body.data(), 8);
         return detail::envelope(c, [&](std::vector<char>& out) { return run(c, body.subspan(8), &signature, out); });
      }
   };
}  // namespace psio::graphql::pql
