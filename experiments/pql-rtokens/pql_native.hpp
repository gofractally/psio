#pragma once
// pql_native — EXPERIMENT. A server-side executor that runs a pql query
// straight against reflected C++ types and writes the PSSZ response:
// no query text, no names, no JSON.
//
//   pqln::context ctx;
//   std::vector<char> out;
//   if (pqln::execute(ctx, pql_bytes, root, out)) ...   // out: PSSZ of the
//                                                       // query's result type
//
// It is generic over the root type: per reflected record it builds, at compile
// time, a table of handlers indexed by slot (data members, then methods — the
// numbering psio::graphql uses). A request is two passes over the units:
//
//   scan   checks every unit (slot exists and is visible, a selection set
//          exactly where the field is a record, arguments well formed) and
//          computes each selection set's PSSZ width and fixed-region size
//          (docs/pssz-spec.md §3.2 `fit`);
//   emit   calls the handlers and appends bytes.
//
// The response type is the one a client derives from the same units
// (`derive`): each selection set an extensible record whose members are the
// selected fields in query order; optional / result -> Optional; any range ->
// List. `derive` is here so that a test can decode the bytes with the
// schema-driven codec; a client would run it from the embedded schema.
//
// Supported field and argument types: bool and integers, std::string, records
// with a text adapter whose members are arithmetic (custom scalars such as an
// account number), reflected records, std::optional, psio::graphql::result,
// std::reference_wrapper, and any sized range of those. A member that is
// annotated graphql::hidden, or whose type is none of these, has no handler:
// a query that names its slot is rejected.
//
// Not here: unions, enums, floats, input objects, a cost limit.

#include <psio/adapter.hpp>
#include <psio/graphql.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_builder.hpp>
#include <psio/schema_ir.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace pqln
{
   inline constexpr std::uint16_t SET = 0x1000, ARGS = 0x2000;
   inline constexpr int           max_depth = 32;

   struct set_info
   {
      std::uint8_t  w     = 0;
      std::uint32_t fixed = 0;  // bytes of the fixed region, all selected fields written
   };

   struct context
   {
      const std::uint8_t*        units   = nullptr;
      std::uint32_t              n_units = 0;
      const std::uint8_t*        heap    = nullptr;
      std::uint32_t              n_heap  = 0;
      std::vector<set_info>      info;    // by the unit index of a set's first unit
      std::vector<std::uint32_t> slots;   // offset-slot positions of the records being written
      std::vector<std::string>   errors;  // field errors, in response order
      const char*                invalid = nullptr;
      std::vector<char>*         out     = nullptr;

      std::uint16_t unit(std::uint32_t i) const noexcept
      {
         return static_cast<std::uint16_t>(units[2 * i] | (units[2 * i + 1] << 8));
      }
      bool fail(const char* why) noexcept
      {
         invalid = why;
         return false;
      }
   };

   // ── Type classification ─────────────────────────────────────────────
   template <typename T>
   struct optional_of : std::false_type
   {
   };
   template <typename X>
   struct optional_of<std::optional<X>> : std::true_type
   {
      using type = X;
   };
   template <typename T>
   struct refwrap_of : std::false_type
   {
   };
   template <typename X>
   struct refwrap_of<std::reference_wrapper<X>> : std::true_type
   {
      using type = std::remove_const_t<X>;
   };
   template <typename T>
   concept string_like = std::same_as<T, std::string> || std::same_as<T, std::string_view>;
   template <typename T>
   concept optional_like = optional_of<T>::value;
   template <typename T>
   concept result_like = !optional_like<T> && requires(const T& r) {
      { r.has_value() } -> std::convertible_to<bool>;
      *r;
      { r.error() } -> std::convertible_to<std::string_view>;
   };
   template <typename T>
   concept scalar_record = psio::Reflected<T> && psio::has_adapter_v<T, psio::text_category>;
   template <typename T>
   concept range_like = !string_like<T> && requires(const T& t) {
      t.begin();
      t.end();
      { t.size() } -> std::convertible_to<std::size_t>;
   };
   template <typename T>
   concept record_like = psio::Reflected<T> && !scalar_record<T>;

   template <typename T>
   using inner_of = std::remove_cvref_t<decltype(*std::declval<const T&>())>;
   template <typename T>
   using element_of = std::remove_cvref_t<decltype(*std::declval<const T&>().begin())>;

   template <typename T>
   constexpr bool all_members_arithmetic()
   {
      return []<std::size_t... I>(std::index_sequence<I...>) {
         return (std::is_arithmetic_v<typename psio::reflect<T>::template member_type<I>> && ...);
      }(std::make_index_sequence<psio::reflect<T>::member_count>{});
   }
   template <typename T>
   constexpr bool fixed_leaf_v = std::is_arithmetic_v<T> && !std::is_floating_point_v<T>;
   template <scalar_record T>
   constexpr bool fixed_leaf_v<T> = all_members_arithmetic<T>();

   template <typename T>
   constexpr std::uint32_t fixed_size()
   {
      if constexpr (std::is_arithmetic_v<T>)
         return sizeof(T);
      else
         return []<std::size_t... I>(std::index_sequence<I...>) {
            return (std::uint32_t{0} + ... + sizeof(typename psio::reflect<T>::template member_type<I>));
         }(std::make_index_sequence<psio::reflect<T>::member_count>{});
   }
   template <typename T>
   void put_fixed(char* to, const T& v) noexcept
   {
      if constexpr (std::is_arithmetic_v<T>)
         std::memcpy(to, &v, sizeof(T));
      else
         [&]<std::size_t... I>(std::index_sequence<I...>) {
            ((std::memcpy(to, &(v.*psio::reflect<T>::template member_pointer<I>),
                          sizeof(typename psio::reflect<T>::template member_type<I>)),
              to += sizeof(typename psio::reflect<T>::template member_type<I>)),
             ...);
         }(std::make_index_sequence<psio::reflect<T>::member_count>{});
   }
   template <typename T>
   void get_fixed(const std::uint8_t* from, T& v) noexcept
   {
      if constexpr (std::is_arithmetic_v<T>)
         std::memcpy(&v, from, sizeof(T));
      else
         [&]<std::size_t... I>(std::index_sequence<I...>) {
            ((std::memcpy(&(v.*psio::reflect<T>::template member_pointer<I>), from,
                          sizeof(typename psio::reflect<T>::template member_type<I>)),
              from += sizeof(typename psio::reflect<T>::template member_type<I>)),
             ...);
         }(std::make_index_sequence<psio::reflect<T>::member_count>{});
   }

   template <typename T>
   constexpr bool supported_v = fixed_leaf_v<T> || string_like<T> || record_like<T>;
   template <typename T>
      requires refwrap_of<T>::value
   constexpr bool supported_v<T> = supported_v<typename refwrap_of<T>::type>;
   template <typename T>
      requires optional_like<T> || result_like<T>
   constexpr bool supported_v<T> = supported_v<inner_of<T>>;
   template <range_like T>
      requires(!psio::Reflected<T>)
   constexpr bool supported_v<T> = supported_v<element_of<T>>;

   // docs/pssz-spec.md §3.4: can the encoding be zero bytes? (Then an
   // enclosing optional needs its selector byte.)
   template <typename T>
   constexpr bool can_be_empty_v = string_like<T> || (range_like<T> && !psio::Reflected<T>);
   template <typename T>
      requires refwrap_of<T>::value
   constexpr bool can_be_empty_v<T> = can_be_empty_v<typename refwrap_of<T>::type>;
   template <typename T>
      requires optional_like<T> || result_like<T>
   constexpr bool can_be_empty_v<T> = !can_be_empty_v<inner_of<T>>;

   template <typename T>
   constexpr bool nullable_v = optional_like<T> || result_like<T>;

   template <typename T>
   struct node;

   // ── scan ────────────────────────────────────────────────────────────
   struct field_scan
   {
      bool                         fixed = false;
      std::uint32_t                size  = 0;
      std::optional<std::uint64_t> bound;  // of a variable field; nullopt: unbounded
   };

   template <typename T>
   bool scan_set(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound);

   template <typename F>
   bool scan(context& c, bool has_set, std::uint32_t b, std::uint32_t e, int depth,
             std::optional<std::uint64_t>& bound)
   {
      if constexpr (refwrap_of<F>::value)
         return scan<typename refwrap_of<F>::type>(c, has_set, b, e, depth, bound);
      else if constexpr (fixed_leaf_v<F>)
      {
         bound = fixed_size<F>();
         return !has_set || c.fail("a selection set on a scalar");
      }
      else if constexpr (string_like<F>)
      {
         bound = std::nullopt;
         return !has_set || c.fail("a selection set on a scalar");
      }
      else if constexpr (nullable_v<F>)
      {
         std::optional<std::uint64_t> inner;
         if (!scan<inner_of<F>>(c, has_set, b, e, depth, inner))
            return false;
         bound = inner ? std::optional<std::uint64_t>{1 + *inner} : std::nullopt;
         return true;
      }
      else if constexpr (record_like<F>)
         return has_set ? scan_set<F>(c, b, e, depth + 1, bound) : c.fail("a record without a selection set");
      else
      {
         std::optional<std::uint64_t> inner;
         bound = std::nullopt;
         return scan<element_of<F>>(c, has_set, b, e, depth, inner);
      }
   }

   inline bool skip_args(context& c, std::uint32_t& at, std::uint32_t e, std::size_t params)
   {
      for (;;)
      {
         if (at >= e)
            return c.fail("arguments run past the selection set");
         const std::uint16_t a = c.unit(at++);
         const unsigned      src = (a >> 8) & 3;
         if (((a >> 10) & 31u) >= params || src == 3)
            return c.fail("no such argument");
         if (src == 1 && (at >= e || c.unit(at++) > c.n_heap))
            return c.fail("an argument value outside the heap");
         if (a & 0x8000)
            return true;
      }
   }

   template <typename F>
   bool scan_field(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth, field_scan& fs,
                   std::size_t params)
   {
      std::uint32_t length = 0;
      if (u & SET)
      {
         if (at >= e)
            return c.fail("truncated selection set");
         length = c.unit(at++);
      }
      if (u & ARGS)
      {
         if (params == 0)
            return c.fail("arguments on a field that takes none");
         if (!skip_args(c, at, e, params))
            return false;
      }
      if (length > e - at)
         return c.fail("a selection set longer than its parent");
      if (!scan<F>(c, (u & SET) != 0, at, at + length, depth, fs.bound))
         return false;
      at += length;
      fs.fixed = fixed_leaf_v<F>;
      if constexpr (fixed_leaf_v<F>)
         fs.size = fixed_size<F>();
      return true;
   }

   template <typename T>
   bool scan_set(context& c, std::uint32_t b, std::uint32_t e, int depth, std::optional<std::uint64_t>& bound)
   {
      if (depth > max_depth)
         return c.fail("selection sets nested too deeply");
      if (b == e)
         return c.fail("an empty selection set");
      std::uint64_t k = 1, r = 0;
      bool          bounded = true;
      std::uint32_t fixed_bytes = 0, slot_count = 0;
      for (std::uint32_t at = b; at < e;)
      {
         const std::uint16_t u    = c.unit(at++);
         const std::size_t   slot = u & 0x0FFF;
         if ((u & 0xC000) || slot >= node<T>::slots || !node<T>::scan_table[slot])
            return c.fail("no such field");
         field_scan fs;
         if (!node<T>::scan_table[slot](c, u, at, e, depth, fs))
            return false;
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
      c.info[b]            = {w, fixed_bytes + slot_count * w};
      bound                = bounded ? std::optional<std::uint64_t>{k * w + r} : std::nullopt;
      return true;
   }

   // ── emit ────────────────────────────────────────────────────────────
   struct record_state
   {
      std::size_t  fixed_start;  // of the fixed region, in *out
      std::size_t  at;           // next fixed-region byte
      std::size_t  keep_at;      // `at` after the last field that is not an absent optional
      std::size_t  keep_out;     // out->size() then
      std::uint8_t w;
   };

   inline void put_width(char* to, std::uint64_t v, std::uint8_t w) noexcept { std::memcpy(to, &v, w); }

   template <typename T>
   bool emit_set(context& c, const T& value, std::uint32_t b, std::uint32_t e);

   template <typename F>
   bool emit(context& c, const F& v, std::uint32_t b, std::uint32_t e)
   {
      std::vector<char>& out = *c.out;
      if constexpr (refwrap_of<F>::value)
         return emit<typename refwrap_of<F>::type>(c, v.get(), b, e);
      else if constexpr (fixed_leaf_v<F>)
      {
         const std::size_t at = out.size();
         out.resize(at + fixed_size<F>());
         put_fixed(out.data() + at, v);
         return true;
      }
      else if constexpr (string_like<F>)
      {
         out.insert(out.end(), v.begin(), v.end());
         return true;
      }
      else if constexpr (nullable_v<F>)
      {
         using X = inner_of<F>;
         if (!v.has_value())
         {
            if constexpr (result_like<F>)
               c.errors.emplace_back(std::string_view{v.error()});
            if constexpr (can_be_empty_v<X>)
               out.push_back(0);
            return true;
         }
         if constexpr (can_be_empty_v<X>)
            out.push_back(1);
         return emit<X>(c, *v, b, e);
      }
      else if constexpr (record_like<F>)
         return emit_set<F>(c, v, b, e);
      else
      {
         using X = element_of<F>;
         if constexpr (fixed_leaf_v<X>)
         {
            std::size_t at = out.size();
            out.resize(at + v.size() * fixed_size<X>());
            for (const auto& x : v)
               put_fixed(out.data() + at, x), at += fixed_size<X>();
            return true;
         }
         else
         {
            // An unbounded list of variable elements: a table of 4-byte
            // offsets, relative to the start of the table, then the elements.
            const std::size_t table = out.size();
            out.resize(table + 4 * v.size());
            std::size_t i = 0;
            for (const auto& x : v)
            {
               put_width(out.data() + table + 4 * i++, out.size() - table, 4);
               if (!emit<X>(c, x, b, e))
                  return false;
            }
            return true;
         }
      }
   }

   template <typename F>
   bool emit_field(context& c, const F& v, std::uint32_t b, std::uint32_t e, record_state& r)
   {
      std::vector<char>& out = *c.out;
      if constexpr (fixed_leaf_v<F>)
      {
         put_fixed(out.data() + r.at, v);
         r.at += fixed_size<F>();
      }
      else
      {
         const std::uint64_t offset = out.size() - r.fixed_start;
         if (r.w < 4 && (offset >> (8 * r.w)) != 0)
            return c.fail("an offset does not fit its width");
         put_width(out.data() + r.at, offset, r.w);
         c.slots.push_back(static_cast<std::uint32_t>(r.at));
         r.at += r.w;
         if (!emit<F>(c, v, b, e))
            return false;
         if constexpr (nullable_v<F>)
            if (!v.has_value())
               return true;  // absent: a candidate for trailing pruning
      }
      r.keep_at  = r.at;
      r.keep_out = out.size();
      return true;
   }

   template <typename T>
   bool emit_set(context& c, const T& value, std::uint32_t b, std::uint32_t e)
   {
      std::vector<char>& out        = *c.out;
      const set_info     si         = c.info[b];
      const std::size_t  header     = out.size();
      const std::size_t  slot_base  = c.slots.size();
      out.resize(header + si.w + si.fixed);
      record_state r{header + si.w, header + si.w, header + si.w, out.size(), si.w};
      for (std::uint32_t at = b; at < e;)
      {
         const std::uint16_t u = c.unit(at++);
         if (!node<T>::emit_table[u & 0x0FFF](c, &value, u, at, r))
            return false;
      }
      if (r.keep_at != r.at)
      {
         // Trailing absent optionals are not written (§7.2): drop their
         // slots and selector bytes, and move the offsets that remain.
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

   // ── Arguments ───────────────────────────────────────────────────────
   template <typename P>
   bool read_heap(context& c, std::uint32_t& at, P& out)
   {
      const auto need = [&](std::size_t n) { return n <= c.n_heap - at || c.fail("an argument runs past the heap"); };
      if constexpr (std::same_as<P, bool>)
      {
         if (!need(1))
            return false;
         out = c.heap[at++] != 0;
         return true;
      }
      else if constexpr (std::is_integral_v<P>)
      {
         if constexpr (sizeof(P) == 8)
         {
            if (!need(8))
               return false;
            std::memcpy(&out, c.heap + at, 8);
            at += 8;
         }
         else
         {
            std::int32_t v = 0;
            if (!need(4))
               return false;
            std::memcpy(&v, c.heap + at, 4);
            at += 4;
            out = static_cast<P>(v);
            if (static_cast<std::int64_t>(out) != v && !(std::is_unsigned_v<P> && sizeof(P) == 4))
               return c.fail("an integer argument out of range");
         }
         return true;
      }
      else if constexpr (fixed_leaf_v<P>)
      {
         if (!need(fixed_size<P>()))
            return false;
         get_fixed(c.heap + at, out);
         at += fixed_size<P>();
         return true;
      }
      else if constexpr (std::same_as<P, std::string>)
      {
         std::uint16_t len = 0;
         if (!need(2))
            return false;
         std::memcpy(&len, c.heap + at, 2);
         at += 2;
         if (!need(len))
            return false;
         out.assign(reinterpret_cast<const char*>(c.heap + at), len);
         at += len;
         return true;
      }
      else if constexpr (range_like<P>)
      {
         std::uint16_t count = 0;
         if (!need(2))
            return false;
         std::memcpy(&count, c.heap + at, 2);
         at += 2;
         out.clear();
         for (std::uint16_t i = 0; i < count; ++i)
         {
            typename P::value_type x{};
            if (!read_heap(c, at, x))
               return false;
            out.push_back(std::move(x));
         }
         return true;
      }
      else
         return c.fail("an argument type this executor does not read");
   }

   template <typename P>
   bool read_arg(context& c, unsigned src, unsigned small, std::uint32_t heap_at, P& out)
   {
      if constexpr (optional_like<P>)
      {
         if (src == 2)
         {
            out.reset();
            return true;
         }
         out.emplace();
         return read_arg(c, src, small, heap_at, *out);
      }
      else
      {
         if (src == 2)
            return c.fail("null for an argument that is not nullable");
         if (src == 0)
         {
            if constexpr (std::is_integral_v<P>)
            {
               out = static_cast<P>(small);
               return true;
            }
            else
               return c.fail("an immediate for an argument that is not an integer");
         }
         return read_heap(c, heap_at, out);
      }
   }

   // ── derive: the response type, as schema IR ─────────────────────────
   struct derive_context
   {
      const context&                  c;
      const std::vector<std::string>& keys;
      psio::SchemaBuilder&            builder;
      std::size_t                     key = 0;
   };

   template <typename T>
   psio::AnyType derive_set(derive_context& d, std::uint32_t b, std::uint32_t e);

   template <typename F>
   psio::AnyType derive(derive_context& d, std::uint32_t b, std::uint32_t e)
   {
      namespace st = psio::schema_types;
      if constexpr (refwrap_of<F>::value)
         return derive<typename refwrap_of<F>::type>(d, b, e);
      else if constexpr (fixed_leaf_v<F> || string_like<F>)
         return d.builder.template insert<F>();
      else if constexpr (nullable_v<F>)
         return st::Option{derive<inner_of<F>>(d, b, e)};
      else if constexpr (record_like<F>)
         return derive_set<F>(d, b, e);
      else
         return st::List{derive<element_of<F>>(d, b, e)};
   }

   template <typename F>
   void derive_field(derive_context& d, std::uint16_t u, std::uint32_t& at, psio::schema_types::Object& into)
   {
      const std::uint32_t length = (u & SET) ? d.c.unit(at++) : 0;
      if (u & ARGS)
         for (;;)
         {
            const std::uint16_t a = d.c.unit(at++);
            if (((a >> 8) & 3) == 1)
               ++at;
            if (a & 0x8000)
               break;
         }
      std::string key = d.keys[d.key++];
      into.members.push_back(
         {std::move(key), psio::schema_types::Box<psio::AnyType>{derive<F>(d, at, at + length)}, {}});
      at += length;
   }

   template <typename T>
   psio::AnyType derive_set(derive_context& d, std::uint32_t b, std::uint32_t e)
   {
      psio::schema_types::Object out;
      for (std::uint32_t at = b; at < e;)
      {
         const std::uint16_t u = d.c.unit(at++);
         node<T>::derive_table[u & 0x0FFF](d, u, at, out);
      }
      return out;
   }

   // ── Handler tables ──────────────────────────────────────────────────
   using scan_fn   = bool (*)(context&, std::uint16_t, std::uint32_t&, std::uint32_t, int, field_scan&);
   using emit_fn   = bool (*)(context&, const void*, std::uint16_t, std::uint32_t&, record_state&);
   using derive_fn = void (*)(derive_context&, std::uint16_t, std::uint32_t&, psio::schema_types::Object&);

   template <typename T, std::size_t I>
   struct member_field
   {
      using F = std::remove_cvref_t<typename psio::reflect<T>::template member_type<I>>;
      static bool scan(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth, field_scan& fs)
      {
         return scan_field<F>(c, u, at, e, depth, fs, 0);
      }
      static bool emit(context& c, const void* object, std::uint16_t u, std::uint32_t& at, record_state& r)
      {
         const std::uint32_t length = (u & SET) ? c.unit(at++) : 0;
         const bool          ok =
            emit_field<F>(c, static_cast<const T*>(object)->*psio::reflect<T>::template member_pointer<I>, at,
                          at + length, r);
         at += length;
         return ok;
      }
      static void derive(derive_context& d, std::uint16_t u, std::uint32_t& at, psio::schema_types::Object& into)
      {
         derive_field<F>(d, u, at, into);
      }
   };

   template <typename T, std::size_t M>
   struct method_field
   {
      using R      = psio::reflect<T>;
      using params = typename R::template method_params<M>;
      using F      = std::remove_cvref_t<decltype(R::template invoke_method<M>(std::declval<const T&>(),
                                                                                std::declval<params>()))>;
      static constexpr std::size_t count = std::tuple_size_v<params>;

      static bool scan(context& c, std::uint16_t u, std::uint32_t& at, std::uint32_t e, int depth, field_scan& fs)
      {
         return scan_field<F>(c, u, at, e, depth, fs, count);
      }
      static bool emit(context& c, const void* object, std::uint16_t u, std::uint32_t& at, record_state& r)
      {
         const std::uint32_t length = (u & SET) ? c.unit(at++) : 0;
         params              args{};
         std::uint32_t       given = 0;
         if (u & ARGS)
            for (;;)
            {
               const std::uint16_t a     = c.unit(at++);
               const unsigned      param = (a >> 10) & 31, src = (a >> 8) & 3, small = a & 255;
               const std::uint32_t heap  = src == 1 ? c.unit(at++) : 0;
               bool                ok    = true;
               [&]<std::size_t... P>(std::index_sequence<P...>) {
                  ((param == P ? (void)(ok = read_arg(c, src, small, heap, std::get<P>(args))) : (void)0), ...);
               }(std::make_index_sequence<count>{});
               if (!ok)
                  return false;
               given |= 1u << param;
               if (a & 0x8000)
                  break;
            }
         const bool required = [&]<std::size_t... P>(std::index_sequence<P...>) {
            return ((optional_like<std::tuple_element_t<P, params>> || ((given >> P) & 1)) && ...);
         }(std::make_index_sequence<count>{});
         if (!required)
            return c.fail("a required argument is missing");
         const bool ok =
            emit_field<F>(c, R::template invoke_method<M>(*static_cast<const T*>(object), std::move(args)), at,
                          at + length, r);
         at += length;
         return ok;
      }
      static void derive(derive_context& d, std::uint16_t u, std::uint32_t& at, psio::schema_types::Object& into)
      {
         derive_field<F>(d, u, at, into);
      }
   };

   template <typename T>
   struct node
   {
      using R = psio::reflect<T>;
      static constexpr std::size_t members = R::member_count, slots = R::member_count + R::method_count;

      template <std::size_t I>
      static constexpr bool visible()
      {
         if constexpr (I < members)
            return supported_v<std::remove_cvref_t<typename R::template member_type<I>>> &&
                   !psio::graphql::detail::object_def<T>::template meta<I>().hidden;
         else
            return supported_v<typename method_field<T, I - members>::F>;
      }
      template <std::size_t I>
      static constexpr scan_fn scan_at()
      {
         if constexpr (!visible<I>())
            return nullptr;
         else if constexpr (I < members)
            return &member_field<T, I>::scan;
         else
            return &method_field<T, I - members>::scan;
      }
      template <std::size_t I>
      static constexpr emit_fn emit_at()
      {
         if constexpr (!visible<I>())
            return nullptr;
         else if constexpr (I < members)
            return &member_field<T, I>::emit;
         else
            return &method_field<T, I - members>::emit;
      }
      template <std::size_t I>
      static constexpr derive_fn derive_at()
      {
         if constexpr (!visible<I>())
            return nullptr;
         else if constexpr (I < members)
            return &member_field<T, I>::derive;
         else
            return &method_field<T, I - members>::derive;
      }
      template <std::size_t... I>
      static constexpr std::array<scan_fn, slots> scans(std::index_sequence<I...>) { return {scan_at<I>()...}; }
      template <std::size_t... I>
      static constexpr std::array<emit_fn, slots> emits(std::index_sequence<I...>) { return {emit_at<I>()...}; }
      template <std::size_t... I>
      static constexpr std::array<derive_fn, slots> derives(std::index_sequence<I...>) { return {derive_at<I>()...}; }

      static constexpr std::array<scan_fn, slots>   scan_table   = scans(std::make_index_sequence<slots>{});
      static constexpr std::array<emit_fn, slots>   emit_table   = emits(std::make_index_sequence<slots>{});
      static constexpr std::array<derive_fn, slots> derive_table = derives(std::make_index_sequence<slots>{});
   };

   // ── Entry points ────────────────────────────────────────────────────
   // Header (8 bytes): 'p' version op 0, unit count:u16, heap bytes:u16.
   inline bool open(context& c, std::span<const char> pql)
   {
      const auto* d = reinterpret_cast<const std::uint8_t*>(pql.data());
      c.invalid     = nullptr;
      c.errors.clear();
      c.slots.clear();
      if (pql.size() < 8 || d[0] != 'p' || d[1] != 1 || d[2] != 0 || d[3] != 0)
         return c.fail("not a pql query");
      c.n_units = static_cast<std::uint32_t>(d[4] | (d[5] << 8));
      c.n_heap  = static_cast<std::uint32_t>(d[6] | (d[7] << 8));
      if (pql.size() != 8 + 2 * std::size_t{c.n_units} + c.n_heap)
         return c.fail("the size does not match the header");
      c.units = d + 8;
      c.heap  = c.units + 2 * std::size_t{c.n_units};
      c.info.assign(c.n_units, {});
      return true;
   }

   // Runs `pql` against `root`, appending the PSSZ response to `out`.
   // false: the query is malformed (ctx.invalid says why); `out` is restored.
   template <typename Root>
   bool execute(context& c, std::span<const char> pql, const Root& root, std::vector<char>& out)
   {
      std::optional<std::uint64_t> bound;
      if (!open(c, pql) || !scan_set<Root>(c, 0, c.n_units, 0, bound))
         return false;
      const std::size_t start = out.size();
      c.out                   = &out;
      if (!emit_set<Root>(c, root, 0, c.n_units))
      {
         out.resize(start);
         return false;
      }
      return true;
   }

   // The schema IR of the response of an (already scanned) query.
   template <typename Root>
   psio::AnyType derive_response(const context& c, const std::vector<std::string>& keys,
                                 psio::SchemaBuilder& builder)
   {
      derive_context d{c, keys, builder};
      return derive_set<Root>(d, 0, c.n_units);
   }
}  // namespace pqln
