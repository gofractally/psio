#pragma once
//
// psio/pssz.hpp — pSSZ (PsiSSZ) format tag.
//
// Successor to the legacy fracpack prototype, which is retained for benchmarks.
//
// pSSZ is a variable-width variant of SSZ — offsets and container
// headers use 1, 2, or 4 bytes rather than always 4. The width is
// picked automatically per type by `auto_pssz_width_v<T>` from
// the type's declared `maxDynamicData` budget, or the conservative bound
// from `inferred_bound<T>()` when no budget is declared (see max_size.hpp):
//
//   max ≤ 0xff   → W = 1
//   max ≤ 0xffff → W = 2
//   else         → W = 4
//
// A declared budget is authoritative even when current fields need less space.
// Otherwise, `length_bound{.max = N}` annotations bound the inferred width.
// Unbounded types fall back to W = 4. Each nested value retains its own type's
// width; the enclosing record/container uses its own width for its offset table.
// That includes a list: a std::vector bounded by its member's annotations, a
// psio::bounded, a map or a set whose count and elements are bounded writes its
// per-element offset table 1 or 2 bytes wide when its own bound allows it
// (docs/pssz-spec.md 3.2).
//
// Only one public tag: `psio::pssz`. The width choice is a compile-
// time detail of the encode/decode path, not a user-facing knob.
//
// `psio::pssz_<W>` exists as an explicit-width tag for
// byte-parity regression tests against v1; production code should
// always use `pssz` and let width selection happen automatically.
//
// Runtime values never widen their type's offsets. Encoding rejects an offset
// that cannot be represented, and automatic mode enforces declared budgets.
// Annotation-only types require a consumer ABI manifest to freeze their inferred
// widths across schema changes; inference cannot predict future fields.

#include <psio/cpo.hpp>
#include <psio/detail/nested_fwd.hpp>
#include <psio/detail/assoc.hpp>
#include <psio/detail/assoc_order.hpp>
#include <psio/detail/unaligned_iter.hpp>
#include <psio/detail/validate_depth.hpp>
#include <psio/detail/pssz_record_layout.hpp>
#include <psio/detail/variant_util.hpp>
#include <psio/error.hpp>
#include <psio/ext_int.hpp>
#include <psio/format_tag_base.hpp>
#include <psio/adapter.hpp>
#include <psio/max_size.hpp>
#include <psio/reflect.hpp>
#include <psio/stream.hpp>
#include <psio/time.hpp>
#include <psio/transparent.hpp>
#include <psio/trusted.hpp>
#include <psio/validate_strict_walker.hpp>
#include <psio/wire_type.hpp>
#include <psio/wrappers.hpp>  // effective_annotations_for

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>
#include <optional>
#include <variant>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace psio::schema_types
{
   // Fwd decl: Box<T> is the unique_ptr-backed cycle-breaker that lives
   // in schema_ir.hpp; declared here so pssz can recognise it as a
   // transparent wrapper without taking a circular dependency on the
   // schema header.
   template <typename T>
   struct Box;
}  // namespace psio::schema_types

namespace psio {

   template <typename T>
   consteval std::size_t auto_pssz_width() noexcept;

   struct pssz;  // fwd — used by adapter-dispatch trait below.
   template <std::size_t W>
   struct pssz_;  // explicit-width tag (byte-parity testing).

   namespace detail::pssz_impl {

      // ── maxDynamicData enforcement ────────────────────────────────────────
      //
      // Throws codec_exception when the encoded total exceeds T's
      // `maxDynamicData(N)` cap.  The schema author asserted the cap;
      // an encoder that produces > N bytes has violated the wire-size
      // contract, and silently widening defeats the predictability the
      // cap was added to provide.
      //
      // Note: cap is enforced against TOTAL encoded size (fixed +
      // dynamic regions).  The spec describes it as a dynamic-region
      // cap, but the conservative ceiling on total is correct (any
      // total > cap implies dynamic > cap - fixed_overhead, and the
      // fixed overhead for pssz is small).  Refine to a strictly
      // dynamic-only check if the fixed-region delta becomes material.
      // The first failure of a sizing pass run in checked mode (see
      // size_fail below).
      struct size_check
      {
         const char* failure = nullptr;
      };
      // P is the failure policy of a sizing pass (see size_fail below):
      // std::nullptr_t fails fast, size_check* records the first failure.
      template <typename T, typename P = std::nullptr_t>
      constexpr void enforce_max_dynamic(std::size_t total, P check = nullptr)
      {
         constexpr auto cap = ::psio::max_dynamic_data_v<T>;
         if constexpr (cap.has_value())
         {
            if (total > *cap) [[unlikely]]
            {
               if constexpr (!std::is_same_v<P, std::nullptr_t>)
               {
                  if (!check->failure)
                     check->failure = "pssz: encoded size exceeds maxDynamicData cap";
                  return;
               }
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
               throw codec_exception{codec_error{
                  "pssz: encoded size exceeds maxDynamicData cap",
                  static_cast<std::uint32_t>(total), "pssz"}};
#else
               ::psio::codec_abort_without_exceptions(codec_error{
                  "pssz: encoded size exceeds maxDynamicData cap",
                  static_cast<std::uint32_t>(total), "pssz"});
#endif
            }
         }
      }

      // noexcept counterpart for `validate<T>(...)` — returns
      // codec_status::error on cap excess instead of throwing, matching
      // the contract of psio::validate.  Returns ok() when no cap is
      // declared on T.
      template <typename T>
      inline codec_status check_max_dynamic(
         std::span<const char> bytes) noexcept
      {
         constexpr auto cap = ::psio::max_dynamic_data_v<T>;
         if constexpr (cap.has_value())
         {
            if (bytes.size() > *cap)
               return codec_status{codec_error{
                  "pssz: encoded size exceeds maxDynamicData cap",
                  static_cast<std::uint32_t>(bytes.size()), "pssz"}};
         }
         return codec_status{};
      }

      // ── Width → offset integer type ───────────────────────────────────────
      template <std::size_t W>
      struct width_info;

      template <>
      struct width_info<1>
      {
         using offset_t = std::uint8_t;
      };
      template <>
      struct width_info<2>
      {
         using offset_t = std::uint16_t;
      };
      template <>
      struct width_info<4>
      {
         using offset_t = std::uint32_t;
      };

      // ── Box<T> detector ───────────────────────────────────────────────
      //
      // psio::schema_types::Box<T> is the unique_ptr-backed wrapper that
      // breaks recursive cycles in the Schema IR.  pssz treats Box<T>
      // as fully transparent — every CPO forwards to T, wire bytes are
      // identical to what `T` alone produces.  Defined up here so
      // is_fixed<Box<T>> and fixed_size_of<Box<T>> below see it.
      template <typename T>
      struct is_psio_box : std::false_type
      {
      };
      template <typename U>
      struct is_psio_box<::psio::schema_types::Box<U>> : std::true_type
      {
         using elem = U;
      };
      template <typename T>
      inline constexpr bool is_psio_box_v = is_psio_box<T>::value;

      // psio::nested<T> (nested.hpp): a byte list holding the encoding of a
      // T. Variable-size, unbounded, minimum size 0, like vector<u8>.
      using ::psio::detail::is_nested;
      using ::psio::detail::is_nested_v;
      // ── Maps and sets (detail/pssz_assoc.hpp) ─────────────────────────
      //
      // A map / set is the list of its entries / elements in canonical
      // order; each ladder below dispatches here.
      using ::psio::detail::is_assoc_v;
      struct validate_flags;
      struct encode_preflight;
      template <typename T>
      codec_status assoc_check_encode(const T& value, std::size_t depth, encode_preflight bounds);
      template <std::size_t W, bool Auto, typename T, typename A, typename P>
      std::size_t assoc_size(const T& v, P check);
      template <std::size_t W, bool Auto, typename T, typename Sink, typename A>
      void assoc_encode(const T& v, Sink& s);
      template <std::size_t W, bool Auto, typename T, typename A>
      T assoc_decode(std::span<const char> src, std::size_t pos, std::size_t end);
      template <std::size_t W, bool Auto, typename T, typename A>
      codec_status assoc_validate(std::span<const char> src, std::size_t pos, std::size_t end,
                                  std::size_t depth, validate_flags* flags) noexcept;
      // The pairs of reflected types a layout comparison is in the middle
      // of (layout_evolves below): what lets it compare recursive types.
      template <typename... Pairs>
      struct evolve_seen
      {
      };
      template <typename Old, typename New, typename Seen>
      consteval bool assoc_evolves() noexcept;
      template <std::size_t W, bool Auto, typename T, typename A>
      codec_status exact_assoc_distinct(std::span<const char> src, std::size_t pos,
                                        std::size_t end, std::size_t depth) noexcept;

      // ── Shape classification (same as SSZ) ────────────────────────────────

      template <typename T>
      struct is_fixed : std::false_type
      {
      };
      template <>
      struct is_fixed<bool> : std::true_type
      {
      };
      template <typename T>
         requires(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
      struct is_fixed<T> : std::true_type
      {
      };
      // Plain C++ enums (`enum` and `enum class`) are their underlying
      // integer on the wire: sizeof(underlying) little-endian bytes, exactly
      // as the legacy format packed them. An enum is never a Record, even
      // if it is reflected, and an enum routed through a binary adapter is
      // the adapter's payload instead (see the adapter specialization).
      template <typename T>
         requires(std::is_enum_v<T> &&
                  !::psio::has_adapter_v<T, ::psio::binary_category>)
      struct is_fixed<T> : std::true_type
      {
      };
      // A duration / time point is its tick count: the Rep integer
      // (time.hpp), fixed width, little-endian.
      template <::psio::TimeValue T>
      struct is_fixed<T> : std::true_type
      {
      };
      template <typename T, std::size_t N>
      struct is_fixed<std::array<T, N>> : is_fixed<T>
      {
      };

      template <std::size_t N>
      struct is_fixed<::psio::bitvector<N>> : std::true_type
      {
      };

      // 128 / 256-bit integers — fixed-width raw LE bytes.
      template <>
      struct is_fixed<::psio::uint128> : std::true_type
      {
      };
      template <>
      struct is_fixed<::psio::int128> : std::true_type
      {
      };
      template <>
      struct is_fixed<::psio::uint256> : std::true_type
      {
      };

      // Box<T> is transparent for fixed-ness: a Box<fixed-T> is fixed,
      // a Box<variable-T> is variable.  The forward declaration above
      // is enough for is_fixed specialisation; the inner type's
      // fixed-ness drives the result.
      template <typename T>
      struct is_fixed<::psio::schema_types::Box<T>> : is_fixed<T>
      {
      };

      // Positional tuples are encoded as extensible records: the same
      // header, offset slots and optional-suffix rules as a reflected
      // struct, addressed by index instead of by member pointer.
      template <typename T>
      struct is_std_tuple : std::false_type {};
      template <typename... Ts>
      struct is_std_tuple<std::tuple<Ts...>> : std::true_type {};
      // A std::pair is the 2-tuple of its members (a map's value_type,
      // pair<const K, V>, included).
      template <typename A, typename B>
      struct is_std_tuple<std::pair<A, B>> : std::true_type {};
      // A tuple carrying element annotations and a cap (wrappers.hpp): the
      // same positional record, read with those annotations.
      template <typename Meta, typename... Ts>
      struct is_std_tuple<::psio::annotated_tuple<Meta, Ts...>> : std::true_type {};
      template <typename T>
      inline constexpr bool is_std_tuple_v = is_std_tuple<T>::value;

      // A member is seen as the type it is encoded as (wire_type.hpp): a
      // record may hold a psio::view<X>, a std::string_view, a
      // std::span<const E> or a shared packed value, and is laid out,
      // sized and validated as the record holding X, a string, a list of E.
      template <typename T>
      struct record_traits : ::psio::reflect<T>
      {
         template <std::size_t I>
         using member_type =
            ::psio::wire_type_t<typename ::psio::reflect<T>::template member_type<I>>;
      };
      // Whether every member of a reflected record is declared as the type
      // it is encoded as (no view / string_view / span member): only then
      // can the record's memory be its wire image, or the record be decoded.
      template <typename T>
      inline constexpr bool plain_members_v = true;
      template <typename T>
         requires(::psio::Reflected<T> && !std::is_enum_v<T>)
      inline constexpr bool plain_members_v<T> =
         []<std::size_t... Is>(std::index_sequence<Is...>) {
            return (!::psio::is_source_v<typename ::psio::reflect<T>::template member_type<Is>> &&
                    ... && true);
         }(std::make_index_sequence<::psio::reflect<T>::member_count>{});

      // ── Borrowing decode ──────────────────────────────────────────────
      //
      // A record may declare a member as a type that BORROWS from the
      // bytes it is decoded from instead of owning a copy. Decoding such a
      // record fills those members with pointers into the input, which
      // must outlive the record; everything else is decoded as usual.
      // The member shapes that borrow:
      //
      //   std::string_view                        a string member's characters
      //   std::span<const B>, B a byte type       a std::vector<B> member's
      //     (char, signed char, unsigned char,    bytes (dynamic extent)
      //      std::byte, std::int8_t, std::uint8_t)
      //   psio::pssz_view<X> / view<const X, pssz>  a member X, where its bytes
      //                                           are a standalone encoding
      //                                           of X (every reflected
      //                                           record; any type when the
      //                                           position carries neither a
      //                                           cap nor a bound)
      //   std::optional of one of these           present or not
      //   a reflected record with such members    to any depth, and inside
      //                                           std::vector / std::optional
      //                                           / std::array / std::variant
      //                                           / tuples of records
      //
      // Nothing else that only refers to a value can be decoded into: a
      // std::span<const E> of elements wider than a byte (the wire is not
      // aligned for E) or of variable-size elements, a std::span with a
      // fixed extent, a std::vector<std::string_view>, a
      // std::reference_wrapper, a const char*, a tuple of references. Those
      // are compile errors that name this list.
      template <typename D>
      inline constexpr bool is_byte_span_v = false;
      template <typename B>
         requires(sizeof(B) == 1 && std::is_const_v<B> &&
                  ((std::is_integral_v<B> && !std::is_same_v<std::remove_const_t<B>, bool>) ||
                   std::is_same_v<std::remove_const_t<B>, std::byte>))
      inline constexpr bool is_byte_span_v<std::span<B, std::dynamic_extent>> = true;

      // A view type (view.hpp), told without including it.
      template <typename D>
      concept borrowed_view = ::psio::is_source_v<D> && requires(const D& v) {
         typename D::format_type;
         typename D::element_type;
         { v._psio_data() } -> std::convertible_to<std::span<const char>>;
         D{std::span<const char>{}};
      };

      // Whether a member declared as the source type D can borrow.
      template <typename D>
      inline constexpr bool borrowable_source_v =
         std::is_same_v<D, std::string_view> || is_byte_span_v<D> || borrowed_view<D>;
      template <typename D>
         requires ::psio::is_source_v<D>
      inline constexpr bool borrowable_source_v<std::optional<D>> = borrowable_source_v<D>;

      // Whether a T can be decoded into: an owning type, a source that
      // borrows, or a record whose members are such.
      template <typename T>
      inline constexpr bool decodable_v =
         ::psio::is_source_v<T> ? borrowable_source_v<T> : true;
      template <typename T>
         requires(::psio::Reflected<T> && !std::is_enum_v<T> && !::psio::is_source_v<T>)
      inline constexpr bool decodable_v<T> =
         []<std::size_t... Is>(std::index_sequence<Is...>) {
            return (decodable_v<std::remove_cvref_t<
                       typename ::psio::reflect<T>::template member_type<Is>>> &&
                    ... && true);
         }(std::make_index_sequence<::psio::reflect<T>::member_count>{});

      // Whether decoding a T borrows from the input anywhere (so that the
      // result must not outlive the bytes): a borrowing source, or a
      // record / container that holds one.
      template <typename T>
      inline constexpr bool borrows_v = ::psio::is_source_v<T> && borrowable_source_v<T>;
      template <typename T>
         requires(::psio::Reflected<T> && !std::is_enum_v<T> && !::psio::is_source_v<T>)
      inline constexpr bool borrows_v<T> =
         []<std::size_t... Is>(std::index_sequence<Is...>) {
            return (borrows_v<std::remove_cvref_t<
                       typename ::psio::reflect<T>::template member_type<Is>>> ||
                    ... || false);
         }(std::make_index_sequence<::psio::reflect<T>::member_count>{});
      template <typename E, typename Al>
         requires(!::psio::is_source_v<std::vector<E, Al>>)
      inline constexpr bool borrows_v<std::vector<E, Al>> = borrows_v<E>;
      template <typename E>
         requires(!::psio::is_source_v<std::optional<E>>)
      inline constexpr bool borrows_v<std::optional<E>> = borrows_v<E>;
      template <typename E, std::size_t N>
      inline constexpr bool borrows_v<std::array<E, N>> = borrows_v<E>;

      // ── Sources (wire_type.hpp) ───────────────────────────────────────
      //
      // The encode-side walks (preflight, sizing, writing) take the value
      // to encode as any SOURCE of the type they lay out: `T` below is
      // always the wire type, and the value may be a T, or something that
      // is encoded as one — a std::string_view for a std::string, a
      // std::span for a std::vector, a tuple of references for the tuple
      // of values, a std::reference_wrapper, a view. Sub-values are passed
      // down as they are, so sources nest.
      template <typename X>
      using src_t = std::remove_cvref_t<X>;

      template <typename S>
      inline constexpr bool is_ref_wrapper_v = false;
      template <typename X>
      inline constexpr bool is_ref_wrapper_v<std::reference_wrapper<X>> = true;

      // A C string: const char*, char*, char[N] — its characters without
      // the terminating NUL.
      template <typename S>
      inline constexpr bool is_c_string_v =
         std::is_same_v<S, const char*> || std::is_same_v<S, char*> ||
         (std::is_array_v<S> && std::is_same_v<std::remove_extent_t<S>, char>);

      // A value that stands for its own packed bytes (psio::nested_of,
      // psio::packed, psio::method_args_packed: "Packing in place" below):
      // the member it is written as is a nested value or a byte list, and
      // its content is the automatic-profile encoding of `v.source()` as
      // `S::psio_in_place_type`, written straight into the enclosing value.
      template <typename S>
      concept in_place_source = requires { typename S::psio_in_place_type; };

      // A value that stands for its own text (psio::json_of, psio::ijson_of;
      // json.hpp): the member it is written as is a byte list, and its
      // content is that text, measured first (`check`, `size`) and written
      // straight into the enclosing value (`write`).
      template <typename S>
      concept in_place_text = requires(const S& v, char* dst) {
         typename S::psio_in_place_text;
         { v.check() } -> std::same_as<codec_status>;
         { v.size() } -> std::convertible_to<std::size_t>;
         v.write(dst);
      };

      // A view given as a value: validated bytes of a T in the view's
      // format.
      template <typename S>
      concept view_source = ::psio::is_source_v<S> && requires(const S& v) {
         typename S::format_type;
         { v._psio_data() } -> std::convertible_to<std::span<const char>>;
         v.unpack();
      };

      // Whether the bytes of a view of format Fmt are, as they stand, the
      // encoding the walk would write for a T at this position (offset
      // width W, automatic profile or not, carrier A). When they are, a
      // view is re-emitted byte for byte; when they are not — the view is
      // of a member under a cap and is written where there is none, or
      // the other way round — its value is unpacked and encoded again.
      template <typename Fmt, std::size_t W, bool Auto, typename T, typename A>
      inline constexpr bool view_verbatim_v = false;

      // The owned value a source designates (defined after the encoder).
      template <typename T, typename S>
      T materialize(const S& source);

      // What a member's value checks (length bounds, utf8, order, ...) look
      // at: the value itself, or — for a source that carries such checks,
      // which are written against the owning type — the value it designates.
      template <typename S>
      decltype(auto) checkable(const S& value)
      {
         if constexpr (view_source<S>)
            return value.unpack();
         else if constexpr (is_ref_wrapper_v<S>)
            return checkable(value.get());
         else if constexpr (::psio::is_source_v<S>)
            return materialize<::psio::wire_type_t<S>>(value);
         else
            return (value);
      }
      template <typename... Ts>
      struct record_traits<std::tuple<Ts...>>
      {
         PSIO_REQUIRE_TUPLE_SIZE(sizeof...(Ts));
         static constexpr std::size_t member_count = sizeof...(Ts);
         // (A tuple of references — std::tie, std::forward_as_tuple — has
         // the members of the tuple of values.)
         template <std::size_t I>
         using member_type =
            ::psio::detail::wire_element_t<std::tuple_element_t<I, std::tuple<Ts...>>>;
      };

      template <typename Meta, typename... Ts>
      struct record_traits<::psio::annotated_tuple<Meta, Ts...>>
         : record_traits<std::tuple<Ts...>>
      {
      };

      template <typename A, typename B>
      struct record_traits<std::pair<A, B>>
      {
         static constexpr std::size_t member_count = 2;
         template <std::size_t I>
         using member_type = std::remove_const_t<
            ::psio::detail::wire_element_t<std::tuple_element_t<I, std::pair<A, B>>>>;
      };

      template <typename T, std::size_t I, bool = is_std_tuple_v<T>>
      struct record_member_annotations
      {
         using R = record_traits<T>;
         using F = typename R::template member_type<I>;
         // (A text-only as<Tag> — one whose adapter cannot write bytes — is
         // a JSON presentation and no business of a binary format: the
         // member is its plain type here. adapter.hpp binary_annotations.)
         static constexpr auto value = ::psio::binary_annotations<F>(
            ::psio::effective_annotations_for<T, F, R::template member_pointer<I>>::value);
         using value_t = std::remove_cvref_t<decltype(value)>;
      };
      // A plain tuple / pair element has no annotation of its own; an
      // annotated tuple (psio::annotated_tuple: a method's argument tuple)
      // carries one per element.
      template <typename T, std::size_t I>
      constexpr auto tuple_member_specs() noexcept
      {
         if constexpr (requires { typename T::psio_annotated_tuple; })
            return ::psio::detail::ann::at_specs<I>(T::psio_annotations);
         else
            return std::tuple<>{};
      }
      template <typename T, std::size_t I>
      struct record_member_annotations<T, I, true>
      {
         using value_t = std::remove_cvref_t<decltype(tuple_member_specs<T, I>())>;
         static constexpr value_t value = tuple_member_specs<T, I>();
      };

      // ── Annotation carriers (detail/annotation_tree.hpp) ───────────────
      //
      // Every walk below takes, after the value type, the carrier of the
      // annotations of the position it is at: no_ann for a bare position
      // (the default, and what every position without an annotation gets),
      // the member's effective annotations for a record member, and what
      // element(...) / keys(...) / values(...) / at<I>(...) state for the
      // positions below one. The carrier selects the offset width of a
      // nested array, tuple, pair or map entry, exactly as the equivalent
      // wrapper types (psio::bounded, psio::utf8_string) would, and the
      // validator checks its length_bound / utf8 at each position.
      namespace ann = ::psio::detail::ann;
      using ann::no_ann;
      // A record member's carrier: its effective annotations, and the
      // record's explicit maxDynamicData as the cap of the positions beneath.
      template <typename T, std::size_t I>
      struct member_raw
      {
         using value_t = typename record_member_annotations<T, I>::value_t;
         static constexpr value_t     value = record_member_annotations<T, I>::value;
         static constexpr std::size_t cap   = [] {
            if constexpr (::psio::max_dynamic_data_v<T>.has_value())
               return *::psio::max_dynamic_data_v<T>;
            else
               return ann::no_cap;
         }();
      };
      template <typename T, std::size_t I>
      using member_ann = typename ann::normalized<member_raw<T, I>>::type;
      // The carrier of field I of record T reached under carrier A: a
      // reflected record's (or an annotated tuple's) own member annotation;
      // for a plain tuple / pair, what at<I>(...) states in A.
      template <typename T, typename A, std::size_t I>
      struct field_ann_of
      {
         using type = member_ann<T, I>;
      };
      template <typename T, typename A, std::size_t I>
         requires(is_std_tuple_v<T> && !requires { typename T::psio_annotated_tuple; })
      struct field_ann_of<T, A, I>
      {
         using type = ann::at_ann<A, I>;
      };
      template <typename T, typename A, std::size_t I>
      using field_ann = typename field_ann_of<T, A, I>::type;

      template <typename T, typename A>
      consteval std::size_t width_for() noexcept;

      template <std::size_t I, typename T>
      constexpr decltype(auto) record_member(T&& value) noexcept
      {
         using U = std::remove_cvref_t<T>;
         if constexpr (is_std_tuple_v<U>)
            return std::get<I>(std::forward<T>(value));
         else
            return std::forward<T>(value).*(record_traits<U>::template member_pointer<I>);
      }

      // A transparent type (transparent.hpp) is its member, not a record.
      template <typename T>
      concept Record = (::psio::Reflected<T> && !std::is_enum_v<T> &&
                        !::psio::is_transparent_v<T>) ||
                       is_std_tuple_v<T>;

      template <typename T>
      inline constexpr bool is_fixed_v = is_fixed<T>::value;

      template <Record T, std::size_t... Is>
      consteval bool record_fields_all_fixed(std::index_sequence<Is...>)
      {
         using R = record_traits<T>;
         return ((is_fixed_v<typename R::template member_type<Is>> &&
                  !::psio::has_as_override_v<typename record_member_annotations<T, Is>::value_t>) && ...);
      }

      template <Record T>
      consteval bool record_all_fixed()
      {
         using R = record_traits<T>;
         return record_fields_all_fixed<T>(
            std::make_index_sequence<R::member_count>{});
      }

      template <typename T>
      inline constexpr bool has_binary_adapter_v =
         ::psio::has_adapter_v<T, ::psio::binary_category>;

      // A Record is pssz-fixed iff it is DWNC AND all fields are fixed.
      // DWNC skips the u{W} header, so a DWNC all-fixed record is
      // truly constant-size on the wire. Non-DWNC records carry the
      // header and (in a future trailing-pruning implementation)
      // variable-size fixed regions, so they go through the record
      // encode path rather than being inlined as fixed.
      template <Record T>
         requires(!has_binary_adapter_v<T>)
      struct is_fixed<T>
         : std::bool_constant<::psio::is_dwnc_v<T> && record_all_fixed<T>()>
      {
      };

      template <typename T>
         requires(has_binary_adapter_v<T>)
      struct is_fixed<T> : std::false_type
      {
      };

      // A transparent type is exactly as fixed as its member.
      template <typename T>
         requires(::psio::is_transparent_v<T> && !has_binary_adapter_v<T>)
      struct is_fixed<T> : is_fixed<::psio::transparent_inner_t<T>>
      {
      };

      // ── fixed_size_of ─────────────────────────────────────────────────────
      template <typename T>
      constexpr std::size_t fixed_size_of() noexcept;

      template <Record T, std::size_t... Is>
      consteval std::size_t sum_record_fields(std::index_sequence<Is...>)
      {
         using R = record_traits<T>;
         return (fixed_size_of<typename R::template member_type<Is>>() + ... + 0);
      }

      // Size contribution of member I to the pSSZ record's fixed_region.
      // Variable members occupy a `W`-byte offset slot (W = 1, 2, or 4
      // bytes per the per-record width selector).  See ssz.hpp for the
      // rationale on why these are free function templates rather than
      // lambdas-in-folds.
      template <std::size_t W, Record T, std::size_t I>
      consteval std::size_t pssz_member_fixed_size_simple()
      {
         using R = record_traits<T>;
         using F = typename R::template member_type<I>;
         if constexpr (is_fixed_v<F>) return fixed_size_of<F>();
         else                          return W;
      }

      template <std::size_t W, Record T, std::size_t I>
      consteval std::size_t pssz_member_fixed_size_full()
      {
         using R = record_traits<T>;
         using F = typename R::template member_type<I>;
         using eff = typename record_member_annotations<T, I>::value_t;
         constexpr bool override_v = ::psio::has_as_override_v<eff>;
         if constexpr (!override_v && is_fixed_v<F>)
            return fixed_size_of<F>();
         else
            return W;
      }

      template <typename T>
      constexpr std::size_t fixed_size_of() noexcept
      {
         if constexpr (is_psio_box_v<T>)
            return fixed_size_of<typename is_psio_box<T>::elem>();
         else if constexpr (::psio::is_transparent_v<T>)
            return fixed_size_of<::psio::transparent_inner_t<T>>();
         else if constexpr (std::is_same_v<T, bool>)
            return 1;
         else if constexpr (std::is_same_v<T, ::psio::uint256>)
            return 32;
         else if constexpr (std::is_same_v<T, ::psio::uint128> ||
                            std::is_same_v<T, ::psio::int128>)
            return 16;
         else if constexpr (std::is_enum_v<T>)
            return sizeof(std::underlying_type_t<T>);
         else if constexpr (::psio::TimeValue<T>)
            return sizeof(::psio::time_rep_t<T>);
         else if constexpr (std::is_arithmetic_v<T>)
            return sizeof(T);
         else if constexpr (requires { T::bytes_value; T::size_value; })
         {
            // psio::bitvector<N> — declares both size_value and
            // bytes_value; the latter is (N+7)/8.
            return T::bytes_value;
         }
         else if constexpr (requires { typename T::value_type; } &&
                            requires { std::tuple_size<T>::value; })
         {
            using E = typename T::value_type;
            return std::tuple_size<T>::value * fixed_size_of<E>();
         }
         else if constexpr (Record<T>)
         {
            using R = record_traits<T>;
            return sum_record_fields<T>(
               std::make_index_sequence<R::member_count>{});
         }
         else
         {
            return 0;
         }
      }

      // A fixed payload of zero bytes: its span must be empty, a vector of it
      // cannot carry a count, and an optional of it needs a selector (see
      // optional_uses_selector_v below).
      template <typename T>
      inline constexpr bool is_zero_fixed_v = is_fixed_v<T> && fixed_size_of<T>() == 0;

      template <typename T>
      codec_status check_zero_fixed_span(std::span<const char> src, std::size_t pos,
                                         std::size_t end) noexcept
      {
         if constexpr (is_zero_fixed_v<T>)
            if (pos != end || end > src.size())
               return codec_fail("pssz: zero-size fixed payload must be empty", 0, "pssz");
         return codec_ok();
      }

      // ── std-container trait helpers ───────────────────────────────────────
      template <typename T>
      struct is_std_array : std::false_type
      {
      };
      template <typename T, std::size_t N>
      struct is_std_array<std::array<T, N>> : std::true_type
      {
      };

      template <typename T>
      struct is_std_vector : std::false_type
      {
      };
      template <typename T, typename A>
      struct is_std_vector<std::vector<T, A>> : std::true_type
      {
      };

      template <typename T>
      struct is_std_optional : std::false_type
      {
      };
      template <typename T>
      struct is_std_optional<std::optional<T>> : std::true_type
      {
      };

      using ::psio::detail::is_std_variant;

      template <typename T>
      inline constexpr bool is_std_array_v    = is_std_array<T>::value;
      template <typename T>
      inline constexpr bool is_std_vector_v   = is_std_vector<T>::value;
      template <typename T>
      inline constexpr bool is_std_optional_v = is_std_optional<T>::value;
      template <typename T>
      inline constexpr bool is_std_variant_v  = is_std_variant<T>::value;

      template <typename T>
      struct is_bitvector : std::false_type {};
      template <std::size_t N>
      struct is_bitvector<::psio::bitvector<N>> : std::true_type {};

      template <typename T>
      struct is_bitlist : std::false_type {};
      template <std::size_t N>
      struct is_bitlist<::psio::bitlist<N>> : std::true_type {};

      // utf8_string<N>: a string whose bytes must be UTF-8, at most N bytes
      // (utf8_string<> is unbounded). On the wire it is a String (raw bytes
      // to the end of its span); unlike a plain std::string, which is raw
      // bytes, its UTF-8 and length constraints are part of the type and are
      // enforced by encode, decode and every validation mode.
      template <typename T>
      struct is_utf8_string : std::false_type {};
      template <std::size_t N>
      struct is_utf8_string<::psio::utf8_string<N>> : std::true_type {};
      template <typename T>
      inline constexpr bool is_utf8_string_v = is_utf8_string<T>::value;

      // A number whose every byte pattern is a value: validating one checks
      // its size and nothing else.
      template <typename T>
      inline constexpr bool leaf_number_v =
         (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>) ||
         (std::is_enum_v<T> && !::psio::has_invariant_v<T>) ||
         std::is_same_v<T, ::psio::uint128> || std::is_same_v<T, ::psio::int128> ||
         std::is_same_v<T, ::psio::uint256>;

      // psio::bounded<E, N>: a std::vector<E> of at most N elements. On the
      // wire it is the list; N is checked on encode, validate and decode.
      template <typename T>
      inline constexpr bool is_bounded_v = ann::is_bounded<T>::value;

      template <typename T>
      inline constexpr bool is_bitvector_v = is_bitvector<T>::value;
      template <typename T>
      inline constexpr bool is_bitlist_v = is_bitlist<T>::value;

      // ── Optional-suffix evolution ─────────────────────────────────────────
      //
      // A compatible record revision appends only optional fields. Each one
      // occupies a W-byte offset slot, so the writer's fixed-region header
      // tells a reader how many slots were actually written: an older reader
      // skips unknown trailing slots, a newer reader synthesizes None for
      // slots the writer did not emit, and the encoder prunes trailing None
      // fields. DWNC records have no header and are never pruned or extended.
      // See docs/pssz-optional-evolution.md.

      // min_encoded_size(T) > 0 (docs/pssz-spec.md 3.4): whether every
      // encoding of T is at least one byte. This is the true minimum of the
      // encoding, independent of fixed-size classification: an extensible
      // record always has its header, a variant its index, a bitlist its
      // delimiter, a non-empty array of variable elements its offset table,
      // and an optional that itself uses a selector its selector byte. A
      // string, vector, zero-size DWNC record, zero-count array, an adapter
      // without a size contract, and an optional of a positive-minimum
      // payload (whose None is empty) can all encode to zero bytes.
      template <typename T>
      consteval bool positive_min_size()
      {
         if constexpr (is_psio_box_v<T>)
            return positive_min_size<typename is_psio_box<T>::elem>();
         else if constexpr (is_nested_v<T>)
            return false; // A byte list: the inner encoding may be empty.
         else if constexpr (::psio::format_should_dispatch_adapter_v<::psio::pssz, T>)
            return false; // An adapter without a minimum-size contract may encode empty.
         else if constexpr (::psio::is_transparent_v<T>)
            return positive_min_size<::psio::transparent_inner_t<T>>();
         else if constexpr (is_std_optional_v<T>)
            return !positive_min_size<typename T::value_type>();
         else if constexpr (is_std_variant_v<T> || is_bitlist_v<T>)
            return true;
         else if constexpr (is_fixed_v<T>)
            return fixed_size_of<T>() != 0;
         else if constexpr (is_std_array_v<T>)
            return std::tuple_size_v<T> != 0;
         else if constexpr (Record<T>)
            return !::psio::is_dwnc_v<T> || record_traits<T>::member_count != 0;
         else
            return false;
      }

      // Optional presence (docs/pssz-spec.md 5.5). This is the single
      // predicate used by sizing, encoding, decoding, validation and views:
      //   min(V) > 0  → no selector: None is zero bytes, Some is encoding(V).
      //   min(V) == 0 → one selector byte: 00, or 01 followed by encoding(V),
      //                 because an empty span could not tell None from an
      //                 empty Some.
      template <typename V>
      inline constexpr bool optional_uses_selector_v = !positive_min_size<V>();

      // A field may be omitted from the fixed region only when it is a plain
      // std::optional (an `as<Tag>` override owns its own representation).
      template <Record T, std::size_t I>
      inline constexpr bool omittable_field_v =
         is_std_optional_v<typename record_traits<T>::template member_type<I>> &&
         !::psio::has_as_override_v<typename record_member_annotations<T, I>::value_t>;

      // Number of leading fields the encoder writes: everything up to and
      // including the last field that is not an absent trailing optional.
      //
      // Only the trailing run of optional fields can be pruned, so only those
      // are looked at: `required_field_count` is the compile-time floor (one
      // past the last field that is always written), and a record that does
      // not end in an optional has a constant count.
      template <Record T>
      consteval std::size_t required_field_count() noexcept
      {
         using R = record_traits<T>;
         if constexpr (::psio::is_dwnc_v<T>)
            return R::member_count;
         else
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               std::size_t count = 0;
               ((omittable_field_v<T, Is> ? void() : void(count = Is + 1)), ...);
               return count;
            }(std::make_index_sequence<R::member_count>{});
      }
      template <Record T, typename S>
      constexpr std::size_t emitted_field_count(const S& value) noexcept
      {
         constexpr std::size_t N = record_traits<T>::member_count;
         constexpr std::size_t F = required_field_count<T>();
         if constexpr (F == N)
            return N;
         else
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               // Trailing optionals, last first: the first present one ends
               // the walk.
               std::size_t count = F;
               (void)((record_member<N - 1 - Is>(value).has_value()
                          ? (count = N - Is, true)
                          : false) ||
                      ...);
               return count;
            }(std::make_index_sequence<N - F>{});
      }
      // The fixed-region bytes of the fields every value writes.
      template <std::size_t W, Record T>
      consteval std::size_t required_fixed_region() noexcept;

      template <std::size_t W, Record T, std::size_t... Is>
      consteval auto record_layout(std::index_sequence<Is...>)
      {
         return std::array<::psio::detail::pssz_field_layout, sizeof...(Is)>{
            ::psio::detail::pssz_field_layout{
               pssz_member_fixed_size_full<W, T, Is>(),
               ::psio::has_as_override_v<typename record_member_annotations<T, Is>::value_t> ||
                  !is_fixed_v<typename record_traits<T>::template member_type<Is>>,
               omittable_field_v<T, Is>}...};
      }

      // Whether the payload span of an optional<V> field encodes None.
      template <typename V>
      bool optional_span_is_none(std::span<const char> src, std::size_t begin,
                                 std::size_t end) noexcept
      {
         if constexpr (optional_uses_selector_v<V>)
            return begin >= end || src[begin] == 0;
         else
            return begin >= end;
      }

      // Pruning is mandatory: a value has exactly one encoding. A record
      // whose last written slot is an absent optional should have had that
      // slot pruned, so every reader rejects it. When the writer appended
      // slots this reader does not know, the reader's own trailing optional
      // is no longer the last slot and the rule cannot be evaluated for the
      // unknown types; such frames are accepted and reported as unknown.
      // DWNC records carry no header, are never pruned, and are exempt.
      template <Record T, std::size_t... Is>
      bool record_has_unpruned_tail(
         std::span<const char> src,
         const std::array<::psio::detail::pssz_field_span, sizeof...(Is)>& spans,
         bool has_unknown, std::index_sequence<Is...>) noexcept
      {
         if constexpr (::psio::is_dwnc_v<T>)
            return false;
         else
         {
            if (has_unknown) return false;
            bool unpruned = false;
            (([&] {
               if constexpr (omittable_field_v<T, Is>)
               {
                  using F = typename record_traits<T>::template member_type<Is>;
                  const bool last_written =
                     spans[Is].present &&
                     (Is + 1 >= sizeof...(Is) ||
                      !spans[(Is + 1) % sizeof...(Is)].present);
                  if (last_written &&
                      optional_span_is_none<typename F::value_type>(
                         src, spans[Is].begin, spans[Is].end))
                     unpruned = true;
               }
            }()), ...);
            return unpruned;
         }
      }

      // Encoder preflight: node depth, null Box and zero-stride lists are
      // reported before any byte is sized or appended. Depth counting matches
      // the validator: root 0, each present field / element / Some payload /
      // variant payload adds one, a transparent Box adds none.
      //
      // A plain std::string is raw bytes and is not checked here; the
      // utf8_string<N> wrapper must be valid UTF-8 to be encoded.
      //
      // `bounds`: also reject a record member outside its declared
      // length_bound and a bitlist over its capacity, so the encoder never
      // writes a frame its own validator rejects. Tests that need such a
      // frame pass false.
      //
      // The preflight also runs the invariant (invariant.hpp) of every value
      // it walks, innermost first: check_encode_depth_impl is the shape walk
      // of check_encode_shape followed by the type's own check, and every
      // nested value goes through it.
      //
      // What the preflight checks beyond depth, null Box and UTF-8. It is
      // passed down the walk unchanged (as `bounds`, and tested as one: it
      // converts to whether bounds are checked).
      //
      // The two write modes (docs/annotations.md "Reading and writing: the
      // two modes"):
      //   validated()  everything: what `encode_pssz_checked` /
      //                `to_pssz_checked` run. A value that passes has a
      //                frame every validating reader accepts.
      //   fast()       what `psio::encode` / `to_pssz` run: only what leaves
      //                a value without a frame — a null Box, the depth
      //                limit, a nonempty vector of zero-size elements, a
      //                text that does not exist. Nothing the type declares
      //                is checked here; where a declaration decides the
      //                layout (a bound or a cap sets an offset width) the
      //                sizing pass that follows fails for a payload the
      //                width cannot address, as it always did.
      struct encode_preflight
      {
         bool bounds     = true;  // member length_bound, bitlist capacity
         bool invariants = true;  // type invariants
         bool text       = true;  // psio::utf8_string: its bound and UTF-8
         constexpr encode_preflight(bool check_bounds = true, bool check_invariants = true,
                                    bool check_text = true) noexcept
            : bounds(check_bounds), invariants(check_invariants), text(check_text)
         {
         }
         static constexpr encode_preflight validated() noexcept { return {}; }
         static constexpr encode_preflight fast() noexcept { return {false, false, false}; }
         constexpr explicit operator bool() const noexcept { return bounds; }
      };

      // T: the wire type; value: a source of it (see "Sources").
      template <typename T, typename S>
      constexpr codec_status check_encode_shape_as(const S& value, std::size_t depth,
                                         encode_preflight bounds);
      template <typename S>
      constexpr codec_status check_encode_shape(const S& value, std::size_t depth, encode_preflight bounds)
      {
         return check_encode_shape_as<::psio::wire_type_t<S>>(value, depth, bounds);
      }

      // The preflight of `value` encoded as T.
      template <typename T, typename S>
      constexpr codec_status check_encode_as(const S& value, std::size_t depth, encode_preflight bounds = {})
      {
         if constexpr (::psio::has_invariant_v<T> && std::is_same_v<T, S>)
         {
            if (auto status = check_encode_shape_as<T>(value, depth, bounds); !status.ok())
               return status;
            return bounds.invariants ? ::psio::check_invariant(value) : codec_ok();
         }
         else
            return check_encode_shape_as<T>(value, depth, bounds);
      }
      template <typename S>
      constexpr codec_status check_encode_depth_impl(const S& value, std::size_t depth,
                                           encode_preflight bounds = {})
      {
         return check_encode_as<::psio::wire_type_t<S>>(value, depth, bounds);
      }

      template <typename T, typename S>
      constexpr codec_status check_encode_shape_as(const S& value, std::size_t depth,
                                         encode_preflight bounds)
      {
         if (depth > kMaxValidationDepth)
            return codec_fail("pssz: max depth exceeded", 0, "pssz");
         if constexpr (is_ref_wrapper_v<S>)
            return check_encode_as<T>(value.get(), depth, bounds);
         else if constexpr (in_place_source<S>)
         {
            // The value is encoded here, so it is checked here, in full —
            // what psio::nested<X>::from(value) / psio::to_pssz(value)
            // check when the bytes are made first. A nested member is a
            // node at `depth` and the inner root the node below it
            // (nested_impl::pssz_check_encode); a byte list is a leaf, and
            // what it holds is a value of its own.
            if constexpr (S::psio_in_place_descends)
            {
               if (depth + 1 > kMaxValidationDepth)
                  return codec_fail("pssz: max depth exceeded", 0, "pssz");
               return check_encode_as<typename S::psio_in_place_type>(value.source(), depth + 1,
                                                                      bounds);
            }
            else
               return check_encode_as<typename S::psio_in_place_type>(value.source(), 0, bounds);
         }
         else if constexpr (in_place_text<S>)
            // The text is made here, so the value is checked here: a value
            // without a text has no encoding.
            return value.check();
         else if constexpr (view_source<S> || is_c_string_v<S>)
            // A view is over validated bytes; a C string is its characters.
            return codec_ok();
         else if constexpr (is_psio_box_v<T>)
         {
            if (!value.value) return codec_fail("pssz: null Box", 0, "pssz");
            return check_encode_depth_impl(*value.value, depth, bounds);
         }
         else if constexpr (::psio::is_transparent_v<T> &&
                            !::psio::format_should_dispatch_adapter_v<::psio::pssz, T>)
         {
            // The member's own bounds (a transparent type may bound its
            // member: it is then that bounded type).
            if (bounds)
               if (auto st = ::psio::check_transparent_member(
                      value, "pssz: member length_bound violated", "pssz");
                   !st.ok())
                  return st;
            return check_encode_depth_impl(::psio::transparent_inner(value), depth, bounds);
         }
         else if constexpr (is_nested_v<T>)
            return ::psio::detail::nested_impl::pssz_check_encode(value, depth);
         else if constexpr (is_assoc_v<T>)
            return assoc_check_encode(value, depth, bounds);
         else if constexpr (is_bitlist_v<T>)
         {
            if (bounds && value.size() > T::max_size_value)
               return codec_fail("pssz: bitlist bit_count exceeds bound", 0, "pssz");
         }
         else if constexpr (::psio::format_should_dispatch_adapter_v<::psio::pssz, T>)
            return codec_ok();
         else if constexpr (is_std_optional_v<T>)
         {
            if (value) return check_encode_depth_impl(*value, depth + 1, bounds);
         }
         else if constexpr (is_bounded_v<T>)
         {
            if (bounds && value.size() > T::max_size_value)
               return codec_fail("pssz: bounded list exceeds its bound", 0, "pssz");
            return check_encode_shape(value.storage(), depth, bounds);
         }
         else if constexpr (is_std_array_v<T> || is_std_vector_v<T>)
         {
            using E = typename T::value_type;
            if constexpr (is_std_vector_v<T> && is_fixed_v<E>)
               if constexpr (fixed_size_of<E>() == 0)
                  if (!value.empty())
                     return codec_fail("pssz: nonempty zero-size vector is unsupported", 0, "pssz");
            if constexpr (std::is_arithmetic_v<E> ||
                          (std::is_enum_v<E> && !::psio::has_invariant_v<E>))
            {
               // Leaf elements: one depth check covers all of them.
               if (!value.empty() && depth + 1 > kMaxValidationDepth)
                  return codec_fail("pssz: max depth exceeded", 0, "pssz");
            }
            else
               for (const auto& element : value)
               {
                  auto status = check_encode_depth_impl(element, depth + 1, bounds);
                  if (!status.ok()) return status;
               }
         }
         else if constexpr (is_utf8_string_v<T>)
         {
            // The wrapper's constructor checks only the bound; the encoder
            // owns the UTF-8 check (and re-checks the bound defensively).
            if (!bounds.text)
               return codec_ok();
            if (value.size() > T::max_size_value)
               return codec_fail("pssz: utf8_string exceeds its bound", 0, "pssz");
            return ::psio::utf8_spec::validate(
               std::span<const char>(value.data(), value.size()));
         }
         else if constexpr (is_std_variant_v<T>)
            return std::visit([&](const auto& element) {
               return check_encode_depth_impl(element, depth + 1, bounds);
            }, value);
         else if constexpr (Record<T>)
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               codec_status status;
               const auto count = emitted_field_count<T>(value);
               (([&] {
                  if (status.ok() && Is < count)
                  {
                     status = check_encode_depth_impl(record_member<Is>(value), depth + 1,
                                                      bounds);
                     using eff = typename record_member_annotations<T, Is>::value_t;
                     // The member's whole annotation tree: its own
                     // length_bound / utf8 and those of the positions below.
                     if constexpr (ann::has_value_checks_v<
                                      std::remove_cvref_t<
                                         typename record_traits<T>::template member_type<Is>>,
                                      eff> &&
                                   !::psio::has_as_override_v<eff>)
                        if (status.ok() && bounds)
                           status = ::psio::check_member_annotations(
                              checkable(record_member<Is>(value)),
                              record_member_annotations<T, Is>::value,
                              "pssz: member length_bound violated", "pssz");
                  }
               }()), ...);
               (void)count;
               return status;
            }(std::make_index_sequence<record_traits<T>::member_count>{});
         return codec_ok();
      }

      // The width parameter is kept for source compatibility with callers of
      // the evolution line; the walk itself is width-independent.
      template <std::size_t W, typename T>
      constexpr codec_status check_encode_depth(const T& value, std::size_t depth = 0)
      {
         return check_encode_depth_impl(value, depth);
      }
      // ── Sizing ────────────────────────────────────────────────────────────
      //
      // For pSSZ, offsets cost W bytes. The shape remains the same as SSZ.

      [[noreturn]] inline void size_failure(const char* message)
      {
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
         throw codec_exception{codec_error{message, 0, "pssz"}};
#else
         ::psio::codec_abort_without_exceptions(codec_error{message, 0, "pssz"});
#endif
      }
      // Canonical encodings carry no trailing data. A fixed-size value
      // (including a bare top-level scalar and a zero-size payload) must
      // occupy exactly its span on the fail-fast decode paths, as it does in
      // validate. Variable-size values own their whole span by definition.
      template <typename T>
      void enforce_exact_fixed_span(std::span<const char> src, std::size_t pos,
                                    std::size_t end)
      {
         if constexpr (is_fixed_v<T>)
            if (pos > end || end > src.size() || end - pos != fixed_size_of<T>())
               size_failure("pssz: fixed-size value does not match its span");
      }
      // Raise a status produced by a checked helper on a fail-fast path:
      // codec_exception natively, abort when exceptions are disabled.
      [[noreturn]] inline void status_failure(const codec_status& status)
      {
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
         throw codec_exception{status.error()};
#else
         ::psio::codec_abort_without_exceptions(status.error());
#endif
      }
      // Encoder preflight (see check_encode_depth). Runs before sizing so a
      // rejected value never resizes or appends to the destination.
      //
      // This is the preflight of the FAST write (psio::encode, to_pssz): it
      // refuses a value that has no frame and holds nothing against what the
      // type declares (encode_preflight::fast). The validated write is
      // encode_checked below.
      template <typename T>
      constexpr void enforce_encodable(const T& value)
      {
         if (auto status = check_encode_depth_impl(value, 0, encode_preflight::fast());
             !status.ok())
            status_failure(status);
      }
      // What the sizing pass does when a value has no encoding (a size that
      // overflows, a payload past the static offset width, a nested record
      // over its maxDynamicData cap, ...). With no `size_check` it fails
      // fast: the plain encoder. With one it records the first failure and
      // carries on — the sizes computed after it are meaningless and the
      // caller discards them — so the checked encoder can report a status
      // without exceptions.
      //
      // The policy is a type, so the fail-fast pass carries no pointer and
      // tests none: `std::nullptr_t` (the default of every helper below)
      // raises, `size_check*` records.
      [[noreturn, gnu::cold]] inline void size_fail(std::nullptr_t, const char* message)
      {
         size_failure(message);
      }
      [[gnu::cold]] inline void size_fail(size_check* check, const char* message)
      {
         if (!check->failure)
            check->failure = message;
      }
      template <typename P = std::nullptr_t>
      constexpr std::size_t checked_add(std::size_t a, std::size_t b, P check = nullptr)
      {
         if (b > std::numeric_limits<std::size_t>::max() - a) [[unlikely]]
            size_fail(check, "pssz: encoded size overflow");
         return a + b;
      }
      template <typename P = std::nullptr_t>
      constexpr std::size_t checked_multiply(std::size_t a, std::size_t b, P check = nullptr)
      {
         if (a && b > std::numeric_limits<std::size_t>::max() / a) [[unlikely]]
            size_fail(check, "pssz: encoded size overflow");
         return a * b;
      }
      constexpr bool wire_span_fits(std::size_t size) noexcept
      {
         return size <= std::numeric_limits<std::uint32_t>::max();
      }
      template <typename P = std::nullptr_t>
      constexpr void enforce_wire_span(std::size_t size, P check = nullptr)
      {
         if (!wire_span_fits(size)) [[unlikely]]
            size_fail(check, "pssz: variable payload exceeds 32-bit address space");
      }
      template <std::size_t W, typename P = std::nullptr_t>
      constexpr typename width_info<W>::offset_t checked_offset(std::size_t value, P check = nullptr)
      {
         using O = typename width_info<W>::offset_t;
         if (value > std::numeric_limits<O>::max()) [[unlikely]]
            size_fail(check, "pssz: value exceeds the static offset width");
         return static_cast<O>(value);
      }
      // The payload bytes of one container, summed without a branch per
      // element: an overflow sets a flag that is tested once, at the end.
      // (A sum of sizes of values that exist in memory cannot overflow; an
      // adapter's packsize is the one input that could lie.)
      struct size_sum
      {
         std::size_t total    = 0;
         bool        overflow = false;
         constexpr void add(std::size_t n) noexcept
         {
            overflow |= __builtin_add_overflow(total, n, &total);
         }
      };
      // The checks of one container, once: the sum did not overflow, and
      // the largest offset it writes — `last_offset`, the start of its last
      // variable payload; offsets only grow — fits the offset width. With
      // 4-byte offsets the 32-bit span check of the total covers the latter.
      template <std::size_t W, typename P>
      constexpr void enforce_container(const size_sum& sum, std::size_t last_offset, P check)
      {
         if (sum.overflow) [[unlikely]]
            size_fail(check, "pssz: encoded size overflow");
         if constexpr (W < 4)
            (void)checked_offset<W>(last_offset, check);
         else
            (void)last_offset;
         enforce_wire_span(sum.total, check);
      }
      template <typename Sink>
      constexpr void skip_bytes(Sink& sink, std::size_t count)
      {
         // Existing sinks accept signed 32-bit skips. Split larger spans rather
         // than narrowing an otherwise representable u32 offset table.
         constexpr auto chunk = std::size_t(std::numeric_limits<std::int32_t>::max());
         while (count > chunk)
         {
            sink.skip(static_cast<std::int32_t>(chunk));
            count -= chunk;
         }
         sink.skip(static_cast<std::int32_t>(count));
      }
      template <typename T>
      consteval bool fixed_caps_valid()
      {
         if constexpr (is_fixed_v<T>)
            if constexpr (::psio::max_dynamic_data_v<T>.has_value())
               if constexpr (fixed_size_of<T>() > *::psio::max_dynamic_data_v<T>)
                  return false;
         if constexpr (Record<T>)
         {
            using R = record_traits<T>;
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               return ((!is_fixed_v<typename R::template member_type<Is>> ||
                        fixed_caps_valid<typename R::template member_type<Is>>()) && ...);
            }(std::make_index_sequence<R::member_count>{});
         }
         else if constexpr (::psio::is_transparent_v<T>)
            return fixed_caps_valid<::psio::transparent_inner_t<T>>();
         else if constexpr (is_std_array_v<T>)
         {
            using E = typename T::value_type;
            return std::tuple_size<T>::value == 0 || !is_fixed_v<E> || fixed_caps_valid<E>();
         }
         else return true;
      }
      template <typename T, typename P = std::nullptr_t>
      constexpr void enforce_fixed_caps(P check = nullptr)
      {
         if constexpr (!fixed_caps_valid<T>())
            size_fail(check, "pssz: fixed payload exceeds a declared maxDynamicData budget");
      }

      template <std::size_t W, bool Auto = false, typename T, typename A = no_ann,
                typename P = std::nullptr_t>
      constexpr std::size_t size_of_v(const T& v, P check = nullptr);

      template <std::size_t LegacyW, bool Auto, typename T, typename A, typename P, typename S>
      constexpr std::size_t size_of_as(const S& value, P check);
      template <std::size_t LegacyW, bool Auto, typename T, typename Sink, typename A, typename S>
      constexpr void encode_as(const S& v, Sink& s);

      // T: the wire type; v: a source of it (see "Sources").
      template <std::size_t W, bool Auto, typename T, typename A, typename P, typename S>
      constexpr std::size_t size_of_v_impl(const S& v, P check)
      {
         if constexpr (is_ref_wrapper_v<S>)
            return size_of_v_impl<W, Auto, T, A, P>(v.get(), check);
         else if constexpr (in_place_source<S>)
            // The inner value: always the automatic profile, standing alone.
            return size_of_as<0, true, typename S::psio_in_place_type, no_ann, P>(v.source(),
                                                                                 check);
         else if constexpr (in_place_text<S>)
            return v.size();
         else if constexpr (is_c_string_v<S>)
            return ::psio::detail::c_string_view(v).size();
         else if constexpr (view_source<S>)
         {
            if constexpr (view_verbatim_v<typename S::format_type, W, Auto, T, A>)
               return v._psio_data().size();
            else
            {
               const T owned = v.unpack();
               return size_of_v_impl<W, Auto, T, A, P>(owned, check);
            }
         }
         else if constexpr (::psio::format_should_dispatch_adapter_v<
                          ::psio::pssz, T>)
         {
            using Proj = ::psio::adapter<std::remove_cvref_t<T>,
                                          ::psio::binary_category>;
            return Proj::packsize(v);
         }
         else if constexpr (is_psio_box_v<T>)
            return size_of_v<W, Auto, typename is_psio_box<T>::elem, ann::cap_only<A>>(*v.value,
                                                                                    check);
         else if constexpr (::psio::is_transparent_v<T>)
            return size_of_v<W, Auto, ::psio::transparent_inner_t<T>, ann::transparent_ann<T, A>>(
               ::psio::transparent_inner(v), check);
         else if constexpr (is_nested_v<T>)
            return v.size();
         else if constexpr (is_assoc_v<T>)
            return assoc_size<W, Auto, T, A, P>(v, check);
         else if constexpr (is_bounded_v<T>)
            return size_of_v_impl<W, Auto, std::vector<typename T::value_type>, A, P>(
               v.storage(), check);
         else if constexpr (is_fixed_v<T>)
            return fixed_size_of<T>();
         else if constexpr (is_std_array_v<T>)
         {
            constexpr std::size_t N = std::tuple_size<T>::value;
            size_sum    sum{N * W, false};  // the offset table
            std::size_t last = sum.total;
            for (const auto& x : v)
            {
               last = sum.total;
               sum.add(size_of_v<W, Auto, src_t<decltype(x)>, ann::element_ann<A>>(x, check));
            }
            enforce_container<W>(sum, last, check);
            return sum.total;
         }
         else if constexpr (is_std_vector_v<T>)
         {
            using E = typename T::value_type;
            if constexpr (is_fixed_v<E>)
            {
               if constexpr (is_zero_fixed_v<E>)
                  if (!v.empty()) size_fail(check, "pssz: nonempty zero-size vector is unsupported");
               if constexpr (Auto)
                  if (!v.empty()) enforce_fixed_caps<E>(check);
               return checked_multiply(v.size(), fixed_size_of<E>(), check);
            }
            else
            {
               size_sum    sum{checked_multiply(v.size(), W, check), false};  // the table
               std::size_t last = sum.total;
               for (const auto& x : v)
               {
                  last = sum.total;
                  sum.add(size_of_v<W, Auto, src_t<decltype(x)>, ann::element_ann<A>>(x, check));
               }
               enforce_container<W>(sum, last, check);
               return sum.total;
            }
         }
         else if constexpr (std::is_same_v<T, std::string> || is_utf8_string_v<T>)
            return v.size();
         else if constexpr (is_std_optional_v<T>)
         {
            using V = typename T::value_type;
            // Positive-minimum V needs no selector; a V that can encode to
            // zero bytes uses the 1-byte selector plus its payload.
            if constexpr (!optional_uses_selector_v<V>)
               return v.has_value() ? size_of_v<W, Auto, src_t<decltype(*v)>, A>(*v, check) : 0;
            else
               return checked_add(
                  1, v.has_value() ? size_of_v<W, Auto, src_t<decltype(*v)>, A>(*v, check) : 0,
                  check);
         }
         else if constexpr (is_bitlist_v<T>)
            return (v.size() + 8) / 8;
         else if constexpr (is_std_variant_v<T>)
         {
            std::size_t total = 1;
            if constexpr (std::is_same_v<A, no_ann>)
               std::visit([&](const auto& alt) { total = checked_add(total, size_of_v<W, Auto>(alt, check), check); },
                          v);
            else
               [&]<std::size_t... Js>(std::index_sequence<Js...>) {
                  (([&] {
                      if (v.index() == Js)
                         total = checked_add(
                            total,
                            size_of_v<W, Auto, std::variant_alternative_t<Js, T>,
                                      ann::at_ann<A, Js>>(std::get<Js>(v), check),
                            check);
                   }()),
                   ...);
               }(std::make_index_sequence<std::variant_size_v<T>>{});
            return total;
         }
         else if constexpr (Record<T>)
         {
            using R = record_traits<T>;
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               // Trailing absent optional fields are pruned from the fixed
               // region (never for DWNC), so the region size is a property
               // of the value, bounded above by the type's static layout.
               // The fields before the trailing optionals are always
               // written: their share of the region is a constant, and only
               // the trailing ones are tested against the count.
               constexpr std::size_t required = required_field_count<T>();
               const std::size_t     count    = emitted_field_count<T>(v);
               std::size_t fixed_region       = required_fixed_region<W, T>();
               ((Is >= required && Is < count
                    ? fixed_region += pssz_member_fixed_size_full<W, T, Is>()
                    : std::size_t{0}), ...);
               // u{W} fixed_size header — DWNC types skip it.
               if constexpr (!::psio::is_dwnc_v<T>)
                  (void)checked_offset<W>(fixed_region, check);
               // The fixed region, then the payloads of the variable
               // fields; `last` is where the last of them starts.
               size_sum    sum{fixed_region, false};
               std::size_t last = fixed_region;
               (
                  ([&]
                   {
                      if constexpr (Is >= required)
                         if (Is >= count) return;
                      using F = typename R::template member_type<Is>;
                      using eff =
                         typename record_member_annotations<T, Is>::value_t;
                      constexpr bool override_v =
                         ::psio::has_as_override_v<eff>;
                      if constexpr (override_v)
                      {
                         // Member-level `as<Tag>` forces the field through
                         // the named adapter — a W-byte offset slot (in the
                         // fixed region) plus the adapter's payload.
                         using Tag = ::psio::adapter_tag_of_t<eff>;
                         using Proj = ::psio::adapter<
                            std::remove_cvref_t<F>, Tag>;
                         last = sum.total;
                         sum.add(Proj::packsize(record_member<Is>(v)));
                      }
                      else if constexpr (!is_fixed_v<F>)
                      {
                         last = sum.total;
                         sum.add(size_of_v<W, Auto, src_t<decltype(record_member<Is>(v))>,
                                           field_ann<T, A, Is>>(record_member<Is>(v), check));
                      }
                   }()),
                  ...);
               (void)count;
               enforce_container<W>(sum, last, check);
               return sum.total + (::psio::is_dwnc_v<T> ? 0 : W);
            }(std::make_index_sequence<R::member_count>{});
         }
         else
         {
            PSIO_REJECT_MULTI_ASSOC("psio::pssz", T);
            static_assert(sizeof(T) == 0,
                          "psio::pssz: unsupported type in size_of_v");
            return 0;
         }
      }

      template <std::size_t W, Record T>
      consteval std::size_t required_fixed_region() noexcept
      {
         return []<std::size_t... Is>(std::index_sequence<Is...>) {
            return (pssz_member_fixed_size_full<W, T, Is>() + ... + std::size_t{0});
         }(std::make_index_sequence<required_field_count<T>()>{});
      }

      // The size of `value` encoded as T (T: the wire type).
      template <std::size_t LegacyW, bool Auto, typename T, typename A, typename P, typename S>
      constexpr std::size_t size_of_as(const S& value, P check)
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         if constexpr (Auto) enforce_fixed_caps<T>(check);
         const auto total = size_of_v_impl<W, Auto, T, A, P>(value, check);
         if constexpr (Auto) enforce_max_dynamic<T>(total, check);
         return total;
      }
      // S: the type of the value, which may be a source of its wire type.
      template <std::size_t LegacyW, bool Auto, typename S, typename A, typename P>
      constexpr std::size_t size_of_v(const S& value, P check)
      {
         return size_of_as<LegacyW, Auto, ::psio::wire_type_t<S>, A, P>(value, check);
      }

      // ── Encoding ──────────────────────────────────────────────────────────

      using sink_t = std::vector<char>;

      template <std::size_t W, typename Sink>
      constexpr void write_offset(Sink& s, std::size_t pos, std::size_t value)
      {
         using O = typename width_info<W>::offset_t;
         O ov   = checked_offset<W>(value);
         s.rewrite(pos, &ov, W);
      }

      template <std::size_t LegacyW, bool Auto = false, typename T, typename Sink,
                typename A = no_ann>
      constexpr void encode_value(const T& v, Sink& s);

      // A list (std::vector, psio::bounded) whose offset table is W wide.
      // EA: the carrier of one element.
      // v: a std::vector<E>, or any source of one (a std::span, a vector of
      // sources of E): size(), empty(), operator[] and iteration.
      template <std::size_t W, bool Auto, typename E, typename Sink, typename EA, typename L>
      [[gnu::always_inline]] constexpr void encode_list(const L& v, Sink& s)
      {
         if constexpr (is_fixed_v<E>)
         {
            if constexpr (is_zero_fixed_v<E>)
               if (!v.empty()) size_failure("pssz: nonempty zero-size vector is unsupported");
            // Bulk memcpy for arithmetic OR memcpy-layout records.
            constexpr bool is_arith =
               std::is_arithmetic_v<E> && !std::is_same_v<E, bool>;
            constexpr bool is_memcpy_record =
               (Record<E> || ::psio::is_transparent_v<E>) && plain_members_v<E> &&
               std::is_trivially_copyable_v<E> && fixed_size_of<E>() == sizeof(E);
            // (Only when the list really holds E objects, contiguously.)
            constexpr bool holds_wire =
               std::is_same_v<src_t<typename L::value_type>, E> &&
               requires { { v.data() } -> std::convertible_to<const E*>; };
            if constexpr ((is_arith || is_memcpy_record) && holds_wire)
            {
               if (!v.empty())
                  s.write(v.data(), v.size() * sizeof(E));
            }
            else
            {
               for (const auto& x : v)
                  encode_value<W, Auto>(x, s);
            }
         }
         else
         {
            const std::size_t n     = v.size();
            const std::size_t table = s.written();
            skip_bytes(s, checked_multiply(n, W));
            for (std::size_t i = 0; i < n; ++i)
            {
               write_offset<W>(s, table + i * W,
                               s.written() - table);
               encode_value<W, Auto, src_t<decltype(v[i])>, Sink, EA>(v[i], s);
            }
         }
      }

      // Sink-templated encoder. Top-level tag_invoke pre-sizes the
      // output buffer via size_of_v then walks once with
      // fast_buf_stream — same algorithm v1's convert_to_pssz uses.
      //
      // T: the wire type; v: a source of it (see "Sources"). W is resolved.
      template <std::size_t W, bool Auto, typename T, typename Sink, typename A, typename S>
      constexpr void encode_value_impl(const S& v, Sink& s)
      {
         if constexpr (is_ref_wrapper_v<S>)
         {
            encode_value_impl<W, Auto, T, Sink, A>(v.get(), s);
            return;
         }
         else if constexpr (in_place_source<S>)
         {
            // Straight into the enclosing value's buffer: every offset the
            // inner value writes is relative to a position inside it.
            encode_as<0, true, typename S::psio_in_place_type, Sink, no_ann>(v.source(), s);
            return;
         }
         else if constexpr (in_place_text<S>)
         {
            // Straight into the enclosing value's buffer where the sink
            // is one (every encoder that returns or appends to a buffer).
            const std::size_t n = v.size();
            if constexpr (std::is_same_v<Sink, ::psio::size_stream>)
               s.size += n;
            else if constexpr (std::is_same_v<Sink, ::psio::fast_buf_stream> ||
                               std::is_same_v<Sink, ::psio::fixed_buf_stream>)
            {
               if (n > static_cast<std::size_t>(s.end - s.pos))
                  ::psio::codec_abort(::psio::codec_error{"stream overrun", 0, "pssz"});
               v.write(s.pos);
               s.pos += n;
            }
            else
            {
               const std::unique_ptr<char[]> text(new char[n ? n : 1]);
               v.write(text.get());
               s.write(text.get(), n);
            }
            return;
         }
         else if constexpr (is_c_string_v<S>)
         {
            const auto text = ::psio::detail::c_string_view(v);
            if (!text.empty())
               s.write(text.data(), text.size());
            return;
         }
         else if constexpr (view_source<S>)
         {
            if constexpr (view_verbatim_v<typename S::format_type, W, Auto, T, A>)
            {
               const std::span<const char> bytes = v._psio_data();
               if (!bytes.empty())
                  s.write(bytes.data(), bytes.size());
            }
            else
            {
               const T owned = v.unpack();
               encode_value_impl<W, Auto, T, Sink, A>(owned, s);
            }
            return;
         }
         // Adapter dispatch must be the FIRST branch of the if-else
         // chain — separating it from the chain leaves the trailing
         // `else { static_assert(sizeof(T)==0, ...) }` instantiated for
         // non-reflected adapter types, which trips at compile time
         // even though the runtime path returns from the adapter
         // branch. Chaining via `else if constexpr` discards the tail.
         else if constexpr (::psio::format_should_dispatch_adapter_v<
                          ::psio::pssz, T>)
         {
            // Adapter encode methods assume a vector<char>-like sink;
            // route through a temp vector for non-vector sinks.
            using Proj = ::psio::adapter<std::remove_cvref_t<T>,
                                             ::psio::binary_category>;
            sink_t tmp;
            Proj::encode(v, tmp);
            s.write(tmp.data(), tmp.size());
         }
         else if constexpr (is_psio_box_v<T>)
         {
            encode_value<W, Auto, typename is_psio_box<T>::elem, Sink, ann::cap_only<A>>(*v.value,
                                                                                         s);
            return;
         }
         else if constexpr (::psio::is_transparent_v<T>)
         {
            encode_value<W, Auto, ::psio::transparent_inner_t<T>, Sink,
                         ann::transparent_ann<T, A>>(::psio::transparent_inner(v), s);
            return;
         }
         else if constexpr (is_nested_v<T>)
         {
            // The bytes, as they are: a nested value holds a valid encoding.
            if (v.size() != 0)
               s.write(v.bytes().data(), v.size());
         }
         else if constexpr (is_assoc_v<T>)
            assoc_encode<W, Auto, T, Sink, A>(v, s);
         else if constexpr (is_bounded_v<T>)
            // The list, with this type's own table width.
            encode_list<W, Auto, typename T::value_type, Sink, ann::element_ann<A>>(v.storage(),
                                                                                    s);
         else if constexpr (std::is_same_v<T, bool>)
            s.write(v ? '\x01' : '\x00');
         else if constexpr (std::is_same_v<T, ::psio::uint256>)
            s.write(v.limb, 32);
         else if constexpr (std::is_same_v<T, ::psio::uint128> ||
                            std::is_same_v<T, ::psio::int128>)
            s.write(&v, 16);
         else if constexpr (std::is_enum_v<T>)
         {
            // The underlying integer, little-endian.
            const auto raw = static_cast<std::underlying_type_t<T>>(v);
            s.write(&raw, sizeof(raw));
         }
         else if constexpr (::psio::TimeValue<T>)
         {
            // The tick count, little-endian.
            const auto raw = ::psio::time_ticks(v);
            s.write(&raw, sizeof(raw));
         }
         else if constexpr (std::is_arithmetic_v<T>)
            s.write(&v, sizeof(v));
         else if constexpr (is_std_array_v<T>)
         {
            using E                 = typename T::value_type;
            constexpr std::size_t N = std::tuple_size<T>::value;
            if constexpr (is_fixed_v<E>)
            {
               for (const auto& x : v)
                  encode_value<W, Auto>(x, s);
            }
            else
            {
               const std::size_t table = s.written();
               skip_bytes(s, checked_multiply(N, W));
               for (std::size_t i = 0; i < N; ++i)
               {
                  write_offset<W>(s, table + i * W,
                                  s.written() - table);
                  encode_value<W, Auto, src_t<decltype(v[i])>, Sink, ann::element_ann<A>>(v[i],
                                                                                       s);
               }
            }
         }
         else if constexpr (is_std_vector_v<T>)
            encode_list<W, Auto, typename T::value_type, Sink, ann::element_ann<A>>(v, s);
         else if constexpr (std::is_same_v<T, std::string> || is_utf8_string_v<T>)
            s.write(v.data(), v.size());
         else if constexpr (is_std_optional_v<T>)
         {
            using V = typename T::value_type;
            // pSSZ optional selector rule (matches v1):
            //   min_encoded_size(V) > 0 → no selector;
            //     the byte-span length (0 vs nonzero) disambiguates.
            //   min_encoded_size(V) == 0 → 1-byte Union
            //     selector (0x00 = None, 0x01 + payload = Some).
            if constexpr (!optional_uses_selector_v<V>)
            {
               if (v.has_value())
                  encode_value<W, Auto, src_t<decltype(*v)>, Sink, A>(*v, s);
               // None → no bytes appended.
            }
            else
            {
               if (v.has_value())
               {
                  s.write('\x01');
                  encode_value<W, Auto, src_t<decltype(*v)>, Sink, A>(*v, s);
               }
               else
               {
                  s.write('\x00');
               }
            }
         }
         else if constexpr (is_bitvector_v<T>)
         {
            constexpr std::size_t nbytes = (T::size_value + 7) / 8;
            if constexpr (nbytes > 0)
               s.write(v.data(), nbytes);
         }
         else if constexpr (is_bitlist_v<T>)
         {
            const std::size_t bit_count   = v.size();
            const std::size_t total_bytes = (bit_count + 8) / 8;
            constexpr std::size_t kStack  = 256;
            char              stack_buf[kStack];
            std::vector<char> heap_buf;
            char*             p;
            if (total_bytes <= kStack)
            {
               p = stack_buf;
               std::memset(p, 0, total_bytes);
            }
            else
            {
               heap_buf.assign(total_bytes, 0);
               p = heap_buf.data();
            }
            auto bytes = v.bytes();
            if (!bytes.empty())
               std::memcpy(p, bytes.data(),
                           std::min(bytes.size(), total_bytes));
            p[bit_count >> 3] |=
               static_cast<char>(1u << (bit_count & 7u));
            s.write(p, total_bytes);
         }
         else if constexpr (is_std_variant_v<T>)
         {
            // pSSZ Union: 1-byte selector + value (same shape as SSZ;
            // offsets widths only affect containers holding variable
            // fields, not the selector byte itself).
            static_assert(std::variant_size_v<T> <= 256,
                          "pssz variant selector is u8 (≤ 256 alternatives)");
            s.write(static_cast<char>(v.index()));
            if constexpr (std::is_same_v<A, no_ann>)
               std::visit(
                  [&](const auto& alt) { encode_value<W, Auto>(alt, s); }, v);
            else
               [&]<std::size_t... Js>(std::index_sequence<Js...>) {
                  (([&] {
                      if (v.index() == Js)
                         encode_value<W, Auto, std::variant_alternative_t<Js, T>, Sink,
                                      ann::at_ann<A, Js>>(std::get<Js>(v), s);
                   }()),
                   ...);
               }(std::make_index_sequence<std::variant_size_v<T>>{});
         }
         else if constexpr (Record<T>)
         {
            // Memcpy fast path for DWNC packed memcpy-layout records:
            // wire bytes match memory bytes exactly, no u{W} header.
            // (For non-DWNC records the u{W} header forces the
            // walker; for DWNC + padded records the walker is also
            // needed because layout doesn't match.)
            if constexpr (::psio::is_dwnc_v<T> && std::is_same_v<S, T> &&
                          plain_members_v<T> &&
                          std::is_trivially_copyable_v<T> &&
                          is_fixed_v<T>)
               if constexpr (fixed_size_of<T>() == sizeof(T))
            {
               s.write(&v, sizeof(T));
               return;
            }
            using R = record_traits<T>;
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
               // Only the leading `count` fields are written; trailing
               // absent optionals are pruned (see emitted_field_count).
               // (Only the trailing optionals are tested: see size_of_v_impl.)
               constexpr std::size_t required = required_field_count<T>();
               const std::size_t     count    = emitted_field_count<T>(v);
               std::size_t fixed_region       = required_fixed_region<W, T>();
               ((Is >= required && Is < count
                    ? fixed_region += pssz_member_fixed_size_full<W, T, Is>()
                    : std::size_t{0}), ...);

               // u{W} fixed_size header — the forward-compat slot. DWNC
               // types skip it. Non-DWNC records always carry the header
               // so a reader with a different number of trailing optional
               // fields knows how many bytes of fixed region were written.
               if constexpr (!::psio::is_dwnc_v<T>)
               {
                  using O = typename width_info<W>::offset_t;
                  O hdr   = checked_offset<W>(fixed_region);
                  s.write(&hdr, W);
               }

               const std::size_t container_start = s.written();
               skip_bytes(s, fixed_region);
               std::size_t fixed_cursor = container_start;

               (
                  ([&]
                   {
                      if constexpr (Is >= required)
                         if (Is >= count) return;
                      using F = typename R::template member_type<Is>;
                      const auto& fref = record_member<Is>(v);
                      using eff =
                         typename record_member_annotations<T, Is>::value_t;
                      constexpr bool override_v =
                         ::psio::has_as_override_v<eff>;

                      // The member is held as its wire type (not through a
                      // reference wrapper, a view, ...): its object is its bytes.
                      constexpr bool held = std::is_same_v<src_t<decltype(fref)>, F>;
                      if constexpr (!override_v && is_fixed_v<F>)
                      {
                         if constexpr (held && std::is_same_v<F, bool>)
                         {
                            char b = fref ? '\x01' : '\x00';
                            s.rewrite(fixed_cursor, &b, 1);
                         }
                         else if constexpr (held && (std::is_arithmetic_v<F> ||
                                                     std::is_enum_v<F>))
                         {
                            // sizeof(enum) == sizeof(its underlying type).
                            s.rewrite(fixed_cursor, &fref, sizeof(F));
                         }
                         else if constexpr (held && is_std_array_v<F>)
                         {
                            using E = typename F::value_type;
                            if constexpr (std::is_arithmetic_v<E> &&
                                          !std::is_same_v<E, bool>)
                            {
                               s.rewrite(fixed_cursor, fref.data(),
                                         fixed_size_of<F>());
                            }
                            else
                            {
                               sink_t tmp;
                               ::psio::vector_stream vs{tmp};
                               encode_value<W, Auto>(fref, vs);
                               s.rewrite(fixed_cursor, tmp.data(),
                                         tmp.size());
                            }
                         }
                         else
                         {
                            sink_t tmp;
                            ::psio::vector_stream vs{tmp};
                            encode_value<W, Auto>(fref, vs);
                            s.rewrite(fixed_cursor, tmp.data(),
                                      tmp.size());
                         }
                         fixed_cursor += fixed_size_of<F>();
                      }
                      else
                      {
                         write_offset<W>(s, fixed_cursor,
                                         s.written() - container_start);
                         fixed_cursor += W;
                         if constexpr (override_v)
                         {
                            using Tag = ::psio::adapter_tag_of_t<eff>;
                            using Proj = ::psio::adapter<
                               std::remove_cvref_t<F>, Tag>;
                            sink_t tmp;
                            Proj::encode(fref, tmp);
                            s.write(tmp.data(), tmp.size());
                         }
                         else
                         {
                            encode_value<W, Auto, src_t<decltype(fref)>, Sink,
                                         field_ann<T, A, Is>>(fref, s);
                         }
                      }
                   }()),
                  ...);
               (void)count;
               (void)fixed_cursor;
            }(std::make_index_sequence<R::member_count>{});
         }
         else
         {
            PSIO_REJECT_MULTI_ASSOC("psio::pssz", T);
            static_assert(sizeof(T) == 0,
                          "psio::pssz: unsupported type in encode_value");
         }
      }

      // Writes `v` encoded as T (T: the wire type).
      template <std::size_t LegacyW, bool Auto, typename T, typename Sink, typename A, typename S>
      constexpr void encode_as(const S& v, Sink& s)
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         encode_value_impl<W, Auto, T, Sink, A>(v, s);
      }
      // S: the type of the value, which may be a source of its wire type.
      template <std::size_t LegacyW, bool Auto, typename S, typename Sink, typename A>
      constexpr void encode_value(const S& v, Sink& s)
      {
         encode_as<LegacyW, Auto, ::psio::wire_type_t<S>, Sink, A>(v, s);
      }

      // A sink whose written() / rewrite() positions are relative to where
      // a value starts, over a sink that may already hold bytes. The
      // encoder addresses the offsets it patches by absolute position in
      // its sink, which is right for a buffer it owns from byte 0 and
      // wrong for a caller's stream holding earlier output.
      template <typename Sink>
      struct relative_sink
      {
         Sink&       sink;
         std::size_t base;

         explicit relative_sink(Sink& s) noexcept : sink(s), base(s.written()) {}
         void about_to_write(std::size_t n) { sink.about_to_write(n); }
         void write(char ch) { sink.write(ch); }
         void write(const void* src, std::size_t n) { sink.write(src, n); }
         void rewrite(std::size_t offset, const void* src, std::size_t n)
         {
            sink.rewrite(base + offset, src, n);
         }
         template <typename T>
         void put(const T& v)
         {
            sink.write(&v, sizeof(T));
         }
         template <typename T>
         void write_raw(const T& v)
         {
            put(v);
         }
         template <typename T>
         void rewrite_raw(std::size_t offset, const T& v)
         {
            sink.rewrite(base + offset, &v, sizeof(T));
         }
         void        skip(std::int32_t n) { sink.skip(n); }
         std::size_t written() const noexcept { return sink.written() - base; }
      };
      template <std::size_t W, bool Auto, typename S, typename Sink>
      void encode_relative(const S& v, Sink& sink)
      {
         relative_sink<Sink> out{sink};
         encode_value<W, Auto>(v, out);
      }

      template <std::size_t W, bool Auto, typename T, typename A>
      T decode_value(std::span<const char> src, std::size_t pos, std::size_t end);
      template <typename T, typename S>
      T materialize(const S& source)
      {
         constexpr std::size_t W = width_for<T, no_ann>();
         const std::size_t     total =
            size_of_as<W, true, T, no_ann, std::nullptr_t>(source, nullptr);
         std::vector<char>       bytes(total);
         ::psio::fast_buf_stream sink(bytes.data(), total);
         encode_as<W, true, T, ::psio::fast_buf_stream, no_ann>(source, sink);
         return decode_value<W, true, T, no_ann>(std::span<const char>{bytes}, 0, total);
      }

      // ── Decoding ──────────────────────────────────────────────────────────

      template <std::size_t W>
      std::uint32_t read_offset(std::span<const char> src, std::size_t pos)
      {
         using O = typename width_info<W>::offset_t;
         O v{};
         std::memcpy(&v, src.data() + pos, W);
         return static_cast<std::uint32_t>(v);
      }

      template <std::size_t W, bool Auto, typename T, typename A = no_ann>
      T decode_value(std::span<const char> src, std::size_t pos,
                     std::size_t end);

      template <std::size_t W, bool Auto, Record T, typename A, std::size_t... Is>
      void record_decode_into(std::span<const char> src, std::size_t pos,
                              std::size_t end, T& out,
                              std::index_sequence<Is...>);

      // In-place decode for std::string and bulk-memcpy std::vector.
      // Avoids the temp + move-assign overhead for these field types
      // when called from the Record walker. Falls back to
      // decode_value for other types.
      //
      // Adapter dispatch must come first — see frac_impl::decode_into for
      // why. The record walker has already sliced [pos, end) to exactly
      // the adapter's payload, so we hand it straight to the adapter.
      template <std::size_t LegacyW, bool Auto, typename T, typename A = no_ann>
      void decode_into(std::span<const char> src, std::size_t pos,
                       std::size_t end, T& out)
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         enforce_exact_fixed_span<T>(src, pos, end);
         // (Every profile: a trusted read does not validate, and it does not
         // read outside the bytes it was given either.)
         if (pos > end || end > src.size())
            size_failure("pssz: value span out of bounds");
         if constexpr (Auto)
         {
            enforce_max_dynamic<T>(end - pos);
            enforce_fixed_caps<T>();
         }
         if constexpr (::psio::format_should_dispatch_adapter_v<
                          ::psio::pssz, T>)
         {
            using Proj = ::psio::adapter<std::remove_cvref_t<T>,
                                             ::psio::binary_category>;
            out = Proj::decode(
               std::span<const char>(src.data() + pos, end - pos));
            return;
         }
         else if constexpr (::psio::is_transparent_v<T>)
         {
            decode_into<W, Auto, ::psio::transparent_inner_t<T>, ann::transparent_ann<T, A>>(
               src, pos, end, ::psio::transparent_inner(out));
            // (The trusted read holds nothing against what the type
            // declares: the member's bounds are the validator's to check.)
         }
         else if constexpr (std::is_same_v<T, std::string>)
         {
            // pSSZ string: raw bytes from pos to end (no length).
            out.assign(src.data() + pos, src.data() + end);
         }
         else if constexpr (is_std_vector_v<T>)
         {
            using E = typename T::value_type;
            if constexpr (Auto && is_fixed_v<E>)
               if (end > pos) enforce_fixed_caps<E>();
            constexpr bool is_arith =
               std::is_arithmetic_v<E> && !std::is_same_v<E, bool>;
            constexpr bool is_memcpy_record =
               (Record<E> || ::psio::is_transparent_v<E>) && plain_members_v<E> &&
               std::is_trivially_copyable_v<E> &&
               is_fixed_v<E> && fixed_size_of<E>() == sizeof(E);
            if constexpr (is_arith || is_memcpy_record)
            {
               // Alignment-safe — see detail/unaligned_iter.hpp.
               if (pos > end || (end - pos) % sizeof(E) != 0)
                  size_failure("pssz: vector span not a multiple of element size");
               const std::size_t n = (end - pos) / sizeof(E);
               psio::detail::assign_from_wire(out, src.data() + pos, n);
            }
            else
            {
               out = decode_value<W, Auto, T, A>(src, pos, end);
            }
         }
         else if constexpr (Record<T>)
         {
            // Memcpy fast path mirrors decode_value's, but writes
            // directly into `out` instead of returning a fresh T.
            if constexpr (::psio::is_dwnc_v<T> && plain_members_v<T> &&
                          std::is_trivially_copyable_v<T> &&
                          is_fixed_v<T>)
               if constexpr (fixed_size_of<T>() == sizeof(T))
            {
               std::memcpy(&out, src.data() + pos, sizeof(T));
               return;
            }
            using R = record_traits<T>;
            record_decode_into<W, Auto, T, A>(
               src, pos, end, out,
               std::make_index_sequence<R::member_count>{});
         }
         else
         {
            out = decode_value<W, Auto, T, A>(src, pos, end);
         }
      }

      template <std::size_t W, typename T>
         requires(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
      T decode_arith(std::span<const char> src, std::size_t pos)
      {
         T out{};
         std::memcpy(&out, src.data() + pos, sizeof(T));
         return out;
      }

      // EA: the carrier of one element.
      template <std::size_t W, bool Auto, typename T, std::size_t N, typename EA = no_ann>
      std::array<T, N> decode_array(std::span<const char> src, std::size_t pos,
                                    std::size_t end)
      {
         std::array<T, N> out{};
         if constexpr (N == 0)
            if (pos != end) size_failure("pssz: zero-count array payload must be empty");
         if constexpr (!is_fixed_v<T>) enforce_wire_span(end - pos);
         if constexpr (is_fixed_v<T>)
         {
            const std::size_t esz = fixed_size_of<T>();
            for (std::size_t i = 0; i < N; ++i)
               out[i] = decode_value<W, Auto, T>(src, pos + i * esz,
                                           pos + (i + 1) * esz);
         }
         else if constexpr (N > 0)
         {
            std::array<std::uint32_t, N> offsets{};
            for (std::size_t i = 0; i < N; ++i)
               offsets[i] = read_offset<W>(src, pos + i * W);
            for (std::size_t i = 0; i < N; ++i)
            {
               const std::size_t beg = pos + offsets[i];
               const std::size_t fin =
                  (i + 1 < N) ? (pos + offsets[i + 1]) : end;
               out[i] = decode_value<W, Auto, T, EA>(src, beg, fin);
            }
         }
         return out;
      }

      // Forward declaration — used by decode_vector to decode record
      // elements in-place. Definition appears later in this file.
      template <std::size_t W, bool Auto, Record T, typename A, std::size_t... Is>
      void record_decode_into(std::span<const char> src, std::size_t pos,
                              std::size_t end, T& out,
                              std::index_sequence<Is...>);

      // EA: the carrier of one element.
      template <std::size_t W, bool Auto, typename T, typename EA = no_ann>
      std::vector<T> decode_vector(std::span<const char> src, std::size_t pos,
                                   std::size_t end)
      {
         std::vector<T> out;
         if (pos >= end)
            return out;
         if constexpr (!is_fixed_v<T>) enforce_wire_span(end - pos);
         if constexpr (is_zero_fixed_v<T>)
            size_failure("pssz: nonempty zero-size vector is unsupported");
         else if constexpr (is_fixed_v<T>)
         {
            if constexpr (Auto) enforce_fixed_caps<T>();
            const std::size_t esz = fixed_size_of<T>();
            if ((end - pos) % esz != 0)
               size_failure("pssz: vector span not a multiple of element size");
            const std::size_t n   = (end - pos) / esz;
            // Bulk-memcpy fast path covers arithmetic primitives AND
            // memcpy-layout DWNC packed records (sizeof matches wire).
            constexpr bool is_arith =
               std::is_arithmetic_v<T> && !std::is_same_v<T, bool>;
            constexpr bool is_memcpy_record =
               (Record<T> || ::psio::is_transparent_v<T>) && plain_members_v<T> &&
               std::is_trivially_copyable_v<T> && fixed_size_of<T>() == sizeof(T);
            if constexpr (is_arith || is_memcpy_record)
            {
               // Alignment-safe — see detail/unaligned_iter.hpp.
               psio::detail::assign_from_wire(out, src.data() + pos, n);
            }
            else if constexpr (Record<T>)
            {
               // In-place decode — single bulk zero-init via resize, then
               // write directly into each slot. Mirrors the ssz path.
               out.resize(n);
               using R = record_traits<T>;
               for (std::size_t i = 0; i < n; ++i)
                  record_decode_into<W, Auto, T, EA>(
                     src, pos + i * esz, pos + (i + 1) * esz, out[i],
                     std::make_index_sequence<R::member_count>{});
            }
            else
            {
               out.reserve(n);
               for (std::size_t i = 0; i < n; ++i)
                  out.push_back(decode_value<W, Auto, T>(src, pos + i * esz,
                                                    pos + (i + 1) * esz));
            }
         }
         else
         {
            if (end - pos < W)
               return out;
            const std::uint32_t first = read_offset<W>(src, pos);
            // The offset table lies inside the list. A trusted read makes
            // this one compare too: the count comes from the bytes, and
            // without it a first offset that is not one would size the
            // result (and the walk of the table) by a number the bytes do
            // not back.
            if (first > end - pos)
               size_failure("pssz: offset table past the end of the list");
            const std::size_t   n     = first / W;
            // The offset table is read in place: no temporary copy of it
            // (a heap allocation per list decoded).
            const auto offset_at = [&](std::size_t i) {
               return read_offset<W>(src, pos + i * W);
            };
            if constexpr (Record<T>)
            {
               // In-place: resize then walk each element directly into
               // its slot, avoiding push_back's move-construct.
               out.resize(n);
               using R = record_traits<T>;
               for (std::size_t i = 0; i < n; ++i)
               {
                  const std::size_t beg = pos + offset_at(i);
                  const std::size_t fin =
                     (i + 1 < n) ? (pos + offset_at(i + 1)) : end;
                  record_decode_into<W, Auto, T, EA>(
                     src, beg, fin, out[i],
                     std::make_index_sequence<R::member_count>{});
               }
            }
            else
            {
               out.reserve(n);
               for (std::size_t i = 0; i < n; ++i)
               {
                  const std::size_t beg = pos + offset_at(i);
                  const std::size_t fin =
                     (i + 1 < n) ? (pos + offset_at(i + 1)) : end;
                  out.push_back(decode_value<W, Auto, T, EA>(src, beg, fin));
               }
            }
         }
         return out;
      }

      // Decode in-place: write fields directly into `out`. Used by
      // decode_vector to avoid the per-element `T tmp{}` + move-construct
      // when filling a pre-resized destination.
      //
      // The record frame is resolved by the shared span parser, which reads
      // the writer's fixed-region header: known trailing optional fields the
      // writer pruned decode as None, and unknown appended slots are skipped
      // while still delimiting the last known variable payload.
      // A member (or value) declared as the borrowing type D, whose wire
      // type is F, read from src[pos, end): pointers into `src`, nothing
      // copied. See "Borrowing decode" above for the shapes.
      template <std::size_t LegacyW, bool Auto, typename D, typename F, typename A>
      D borrow_value(std::span<const char> src, std::size_t pos, std::size_t end)
      {
         static_assert(borrowable_source_v<D>,
                       "psio::pssz: this type only refers to a value and cannot borrow it from "
                       "the bytes being decoded. The members that borrow are: std::string_view "
                       "(a string), std::span<const B> of a byte type B with dynamic extent (a "
                       "std::vector<B>), psio::pssz_view<X> (a member X), and std::optional of "
                       "those. A std::span of wider or variable-size elements, a "
                       "std::vector<std::string_view>, a std::reference_wrapper, a const char* "
                       "and a tuple of references cannot: declare the owning type "
                       "(psio::wire_type_t<T>), or read the bytes through a view");
         if (pos > end || end > src.size())
            size_failure("pssz: value span out of bounds");
         if constexpr (std::is_same_v<D, std::string_view>)
            return std::string_view{src.data() + pos, end - pos};
         else if constexpr (is_byte_span_v<D>)
            return D{reinterpret_cast<typename D::pointer>(src.data() + pos), end - pos};
         else if constexpr (is_std_optional_v<D>)
         {
            using DV = typename D::value_type;
            using FV = typename F::value_type;
            if constexpr (!optional_uses_selector_v<FV>)
            {
               if (pos >= end)
                  return D{};
               return D{borrow_value<LegacyW, Auto, DV, FV, A>(src, pos, end)};
            }
            else
            {
               if (pos >= end)
                  size_failure("pssz: optional selector missing");
               if (static_cast<unsigned char>(src[pos]) == 0)
                  return D{};
               return D{borrow_value<LegacyW, Auto, DV, FV, A>(src, pos + 1, end)};
            }
         }
         else
         {
            constexpr std::size_t W = [] {
               if constexpr (Auto) return width_for<F, A>();
               else return LegacyW;
            }();
            static_assert(
               view_verbatim_v<typename D::format_type, W, Auto, F, A>,
               "psio::pssz: this member cannot be borrowed as a view: the cap of the record "
               "that holds it, or the member's annotations, narrow the offset widths of its "
               "encoding, so its bytes are not a standalone encoding of its type (or the view "
               "is of another format than the bytes). Declare the member by value, or state "
               "the bound in its type");
            return D{std::span<const char>(src.data() + pos, end - pos)};
         }
      }

      template <std::size_t LegacyW, bool Auto, Record T, typename A, std::size_t... Is>
      void record_decode_into(std::span<const char> src, std::size_t pos,
                              std::size_t end, T& out,
                              std::index_sequence<Is...> seq)
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         enforce_exact_fixed_span<T>(src, pos, end);
         if constexpr (Auto)
         {
            if (pos > end || end > src.size()) size_failure("pssz: value span out of bounds");
            enforce_max_dynamic<T>(end - pos);
            enforce_fixed_caps<T>();
         }
         using R = record_traits<T>;
         constexpr auto layout = record_layout<W, T>(seq);
         std::array<::psio::detail::pssz_field_span, R::member_count> spans{};
         bool unknown = false;
         if (auto st = ::psio::detail::pssz_record_spans_inline<W>(
                src, pos, end, ::psio::is_dwnc_v<T>, layout, spans, unknown);
             !st.ok())
            status_failure(st);
         if (record_has_unpruned_tail<T>(src, spans, unknown, seq))
            size_failure("pssz: trailing absent optional field was not pruned");
         if constexpr (!is_fixed_v<T>)
            enforce_wire_span(end - pos - (::psio::is_dwnc_v<T> ? 0 : W));

         (
            ([&]
             {
                using F = typename R::template member_type<Is>;
                auto& fref = record_member<Is>(out);
                if (!spans[Is].present)
                {
                   // Only an omittable optional can be absent; the span
                   // parser rejects a missing required field.
                   if constexpr (omittable_field_v<T, Is>) fref.reset();
                   return;
                }
                using eff =
                   typename record_member_annotations<T, Is>::value_t;
                if constexpr (::psio::has_as_override_v<eff>)
                {
                   using Tag = ::psio::adapter_tag_of_t<eff>;
                   using Proj = ::psio::adapter<
                      std::remove_cvref_t<F>, Tag>;
                   fref = Proj::decode(std::span<const char>(
                      src.data() + spans[Is].begin,
                      spans[Is].end - spans[Is].begin));
                }
                else if constexpr (!std::is_same_v<std::remove_cvref_t<decltype(fref)>, F>)
                {
                   // A member declared as a type that refers to its value
                   // (std::string_view, a byte span, a view): it borrows
                   // the member's bytes from `src`.
                   fref = borrow_value<W, Auto, std::remove_cvref_t<decltype(fref)>, F,
                                       field_ann<T, A, Is>>(src, spans[Is].begin,
                                                            spans[Is].end);
                }
                else
                {
                   decode_into<W, Auto, F, field_ann<T, A, Is>>(src, spans[Is].begin,
                                                                spans[Is].end, fref);
                   // This is the TRUSTED read: a member's declared
                   // annotations selected the offset widths this frame is
                   // read with, and nothing more is asked of the value
                   // here. Bounds, utf8, order specs and invariants are
                   // what validate / from_pssz(bytes) check (docs/
                   // annotations.md "Reading and writing: the two modes").
                }
             }()),
            ...);
      }

      template <std::size_t W, bool Auto, Record T, typename A, std::size_t... Is>
      T record_decode(std::span<const char> src, std::size_t pos,
                      std::size_t end, std::index_sequence<Is...> seq)
      {
         T out{};
         record_decode_into<W, Auto, T, A>(src, pos, end, out, seq);
         return out;
      }

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      T decode_owning(std::span<const char> src, std::size_t pos, std::size_t end);

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      T decode_value(std::span<const char> src, std::size_t pos,
                     std::size_t end)
      {
         static_assert(decodable_v<T>,
                       "psio::pssz: a type that only refers to a value cannot be decoded into, "
                       "unless it can borrow from the bytes: a record whose non-owning members "
                       "are std::string_view, std::span<const B> of a byte type, "
                       "psio::pssz_view<X>, or std::optional of those (and those types "
                       "themselves). A tuple of references, a std::span of wider elements, a "
                       "std::vector<std::string_view>, a std::reference_wrapper or a record "
                       "with such a member cannot be decoded into: decode "
                       "psio::wire_type_t<T>, or read the bytes through a view");
         if constexpr (::psio::is_source_v<T>)
            return borrow_value<LegacyW, Auto, T, ::psio::wire_type_t<T>, A>(src, pos, end);
         else
            return decode_owning<LegacyW, Auto, T, A>(src, pos, end);
      }

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      T decode_owning(std::span<const char> src, std::size_t pos, std::size_t end)
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         enforce_exact_fixed_span<T>(src, pos, end);
         // (Every profile: a trusted read does not validate, and it does not
         // read outside the bytes it was given either.)
         if (pos > end || end > src.size())
            size_failure("pssz: value span out of bounds");
         if constexpr (Auto)
         {
            enforce_max_dynamic<T>(end - pos);
            enforce_fixed_caps<T>();
         }
         // Adapter dispatch must chain into the if-else below so the
         // trailing `else { static_assert }` is discarded for non-
         // reflected adapter types — see encode_value's note.
         if constexpr (::psio::format_should_dispatch_adapter_v<
                          ::psio::pssz, T>)
         {
            using Proj = ::psio::adapter<std::remove_cvref_t<T>,
                                             ::psio::binary_category>;
            return Proj::decode(
               std::span<const char>(src.data() + pos, end - pos));
         }
         else if constexpr (is_psio_box_v<T>)
         {
            using E = typename is_psio_box<T>::elem;
            return T{decode_value<W, Auto, E, ann::cap_only<A>>(src, pos, end)};
         }
         else if constexpr (::psio::is_transparent_v<T>)
         {
            T out{};
         {
            decode_into<W, Auto, ::psio::transparent_inner_t<T>, ann::transparent_ann<T, A>>(
               src, pos, end, ::psio::transparent_inner(out));
            // (The trusted read holds nothing against what the type
            // declares: the member's bounds are the validator's to check.)
         }
            return out;
         }
         else if constexpr (is_nested_v<T>)
            return T::unchecked(std::vector<char>(src.data() + pos, src.data() + end));
         else if constexpr (is_assoc_v<T>)
            return assoc_decode<W, Auto, T, A>(src, pos, end);
         else if constexpr (is_bounded_v<T>)
         {
            // The list, with this type's own table width.
            auto items = decode_vector<W, Auto, typename T::value_type, ann::element_ann<A>>(
               src, pos, end);
            // The trusted read does not hold the list against N (the
            // validator does): the wrapper is filled as it is through
            // storage().
            T out;
            out.storage() = std::move(items);
            return out;
         }
         else if constexpr (std::is_same_v<T, bool>)
            return static_cast<unsigned char>(src[pos]) != 0;
         else if constexpr (std::is_same_v<T, ::psio::uint256>)
         {
            T out{};
            std::memcpy(out.limb, src.data() + pos, 32);
            return out;
         }
         else if constexpr (std::is_same_v<T, ::psio::uint128> ||
                            std::is_same_v<T, ::psio::int128>)
         {
            T out{};
            std::memcpy(&out, src.data() + pos, 16);
            return out;
         }
         else if constexpr (std::is_enum_v<T>)
         {
            // Any value of the underlying integer is accepted: the wire
            // carries the integer, and the enumerator set is not part of
            // the format (a newer writer may know enumerators this reader
            // does not). Callers that need a closed set check it themselves.
            std::underlying_type_t<T> raw{};
            std::memcpy(&raw, src.data() + pos, sizeof(raw));
            return static_cast<T>(raw);
         }
         else if constexpr (::psio::TimeValue<T>)
         {
            // Every tick count is a value.
            ::psio::time_rep_t<T> raw{};
            std::memcpy(&raw, src.data() + pos, sizeof(raw));
            return ::psio::time_from_ticks<T>(raw);
         }
         else if constexpr (std::is_arithmetic_v<T>)
            return decode_arith<W, T>(src, pos);
         else if constexpr (std::is_same_v<T, std::string>)
            return std::string(src.data() + pos, src.data() + end);
         else if constexpr (is_utf8_string_v<T>)
         {
            // The trusted read: the bytes, not held against the bound or
            // UTF-8 (the validator's checks).
            if (pos > end || end > src.size())
               size_failure("pssz: value span out of bounds");
            return T::unchecked(std::string(src.data() + pos, src.data() + end));
         }
         else if constexpr (is_std_array_v<T>)
            return decode_array<W, Auto, typename T::value_type,
                                std::tuple_size<T>::value, ann::element_ann<A>>(src, pos, end);
         else if constexpr (is_std_vector_v<T>)
            return decode_vector<W, Auto, typename T::value_type, ann::element_ann<A>>(
               src, pos, end);
         else if constexpr (is_std_optional_v<T>)
         {
            using V = typename T::value_type;
            if constexpr (!optional_uses_selector_v<V>)
            {
               // No selector: length alone disambiguates (empty vs not).
               if (pos >= end)
                  return std::optional<V>{};
               return std::optional<V>{decode_value<W, Auto, V, A>(src, pos, end)};
            }
            else
            {
               // 1-byte Union selector at pos: 0x00 = None, 0x01 = Some.
               // The selector is required, None carries nothing after it,
               // and no other selector value exists.
               if (pos >= end || end > src.size())
                  size_failure("pssz: optional selector missing");
               const std::uint8_t sel =
                  static_cast<unsigned char>(src[pos]);
               if (sel == 0)
               {
                  if (end - pos != 1)
                     size_failure("pssz: optional None has trailing bytes");
                  return std::optional<V>{};
               }
               if (sel != 1)
                  size_failure("pssz: optional selector not 0/1");
               return std::optional<V>{
                  decode_value<W, Auto, V, A>(src, pos + 1, end)};
            }
         }
         else if constexpr (is_std_variant_v<T>)
         {
            const auto idx = static_cast<std::size_t>(
               static_cast<unsigned char>(src[pos]));
            T out;
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
               const bool found = ((idx == Is
                    ? (out = T{std::in_place_index<Is>,
                               decode_value<W, Auto,
                                  std::variant_alternative_t<Is, T>,
                                  ann::at_ann<A, Is>>(
                                  src, pos + 1, end)},
                       true)
                    : false) ||
                  ...);
               (void)found;
            }(std::make_index_sequence<std::variant_size_v<T>>{});
            return out;
         }
         else if constexpr (is_bitvector_v<T>)
         {
            constexpr std::size_t nbytes = (T::size_value + 7) / 8;
            T                     out{};
            if constexpr (nbytes > 0)
               std::memcpy(out.data(), src.data() + pos, nbytes);
            return out;
         }
         else if constexpr (is_bitlist_v<T>)
         {
            T out;
            if (end <= pos)
               return out;
            const std::size_t total_bytes = end - pos;
            const unsigned char last =
               static_cast<unsigned char>(src[end - 1]);
            if (last == 0)
               return out;
            int delim_bit = 7;
            while (delim_bit >= 0 && !((last >> delim_bit) & 1))
               --delim_bit;
            const std::size_t bit_count =
               (total_bytes - 1) * 8 +
               static_cast<std::size_t>(delim_bit);
            auto& bits = out.storage();
            bits.resize(bit_count);
            for (std::size_t i = 0; i < bit_count; ++i)
            {
               const unsigned char b =
                  static_cast<unsigned char>(src[pos + (i >> 3)]);
               bits[i] = (b >> (i & 7)) & 1;
            }
            return out;
         }
         else if constexpr (Record<T>)
         {
            // Memcpy fast path for DWNC packed memcpy-layout records
            // (where wire bytes match memory bytes). Single-record
            // decode hits this; vec<E> already had its own bulk path.
            if constexpr (::psio::is_dwnc_v<T> && plain_members_v<T> &&
                          std::is_trivially_copyable_v<T> &&
                          is_fixed_v<T>)
               if constexpr (fixed_size_of<T>() == sizeof(T))
            {
               T out;
               std::memcpy(&out, src.data() + pos, sizeof(T));
               return out;
            }
            using R = record_traits<T>;
            return record_decode<W, Auto, T, A>(
               src, pos, end, std::make_index_sequence<R::member_count>{});
         }
         else
         {
            PSIO_REJECT_MULTI_ASSOC("psio::pssz", T);
            static_assert(sizeof(T) == 0,
                          "psio::pssz: unsupported type in decode_value");
         }
      }

      // ── Structural validation ─────────────────────────────────────────────
      //
      // Full byte-level walker. Mirrors the SSZ shape but with W-byte
      // offsets and the u{W} fixed_region header on non-DWNC records.
      //
      // Node depth: the root is depth 0; every present record field,
      // sequence element, Some payload and variant payload is one deeper.
      // A transparent Box adds none. Nodes through kMaxValidationDepth are
      // accepted.
      //
      // `flags`, when supplied, carries two things through the walk:
      //   has_unknown    (out) set if any record in the frame carries optional
      //                  suffix slots this reader's layout does not know. Such
      //                  frames are structurally valid (compatible read);
      //                  exact-schema callers reject them.
      //   exact          (in)  exact-schema mode (validate_strict): the bytes of
      //                  a nested value must themselves pass exact validation
      //                  as their type (nested.hpp).
      //   spec_reach     (exact mode, walk state) whether the node being
      //                  validated is one the semantic-spec walk
      //                  (validate_strict_walker.hpp) reaches from the root:
      //                  0 no, 1 yes, 2 yes as the entry of a map (whose key
      //                  and value are then reached). Every node sets it for
      //                  the nodes below and restores it when it returns
      //                  (validate_value_exact).
      //   base_depth     (in)  the node depth of the root of this walk.
      //   in_place       (in)  exact mode also decides canonical form: the
      //                  leaves whose encoding is user code are decoded and
      //                  encoded again (validate_exact_value sets it; a walk
      //                  without it is the exact-schema structural check
      //                  alone, which the tests' reference implementation
      //                  follows with a decode and re-encode of the root).
      struct validate_flags
      {
         bool         has_unknown = false;
         bool         exact       = false;
         std::uint8_t spec_reach  = 0;
         std::size_t  base_depth  = 0;
         bool         in_place    = false;
      };
      inline bool exact_in_place(const validate_flags* flags) noexcept
      {
         return flags && flags->exact && flags->in_place;
      }

      template <std::size_t W, bool Auto, typename T, typename A = no_ann>
      codec_status validate_value(std::span<const char> src, std::size_t pos,
                                  std::size_t end,
                                  std::size_t depth = 0,
                                  validate_flags* flags = nullptr) noexcept;
      template <std::size_t W, bool Auto, typename T, typename A = no_ann>
      codec_status validate_shape(std::span<const char> src, std::size_t pos,
                                  std::size_t end, std::size_t depth,
                                  validate_flags* flags) noexcept;

      // EA: the carrier of one element.
      template <std::size_t W, bool Auto, typename E, typename EA = no_ann>
      codec_status validate_vector_payload(std::span<const char> src,
                                           std::size_t            pos,
                                           std::size_t            end,
                                           std::size_t            depth,
                                           validate_flags* flags) noexcept
      {
         if (pos > end || end > src.size())
            return codec_fail("pssz: vector span out of bounds",
                              static_cast<std::uint32_t>(pos), "pssz");
         if (pos == end)
            return codec_ok();

         if constexpr (is_zero_fixed_v<E>)
            return codec_fail("pssz: nonempty zero-size vector is unsupported", 0, "pssz");
         else if constexpr (is_fixed_v<E>)
         {
            if constexpr (Auto && !fixed_caps_valid<E>())
               return codec_fail("pssz: fixed payload exceeds a declared maxDynamicData budget", 0, "pssz");
            const std::size_t esz = fixed_size_of<E>();
            if ((end - pos) % esz != 0)
               return codec_fail("pssz: vector span not a multiple of "
                                 "element size",
                                 static_cast<std::uint32_t>(pos), "pssz");
            if constexpr ((std::is_arithmetic_v<E> && !std::is_same_v<E, bool>) ||
                          (std::is_enum_v<E> && !::psio::has_invariant_v<E>))
            {
               // Leaf elements with no invalid bit patterns: the only check
               // a per-element walk would perform is the node depth.
               if (depth + 1 > kMaxValidationDepth)
                  return codec_fail("pssz: max depth exceeded",
                                    static_cast<std::uint32_t>(pos), "pssz");
            }
            else
            {
               const std::size_t n = (end - pos) / esz;
               for (std::size_t i = 0; i < n; ++i)
               {
                  auto st = validate_value<W, Auto, E>(src, pos + i * esz,
                                                  pos + (i + 1) * esz,
                                                  depth + 1, flags);
                  if (!st.ok()) return st;
               }
            }
            return codec_ok();
         }
         else
         {
            // Variable-element list with W-byte offset table.
            if (end - pos < W)
               return codec_fail("pssz: variable list missing offset table",
                                 static_cast<std::uint32_t>(pos), "pssz");
            if (!wire_span_fits(end - pos))
               return codec_fail("pssz: variable payload exceeds32-bit address space", 0, "pssz");
            const std::uint32_t span =
               static_cast<std::uint32_t>(end - pos);
            const std::uint32_t first = read_offset<W>(src, pos);
            // A nonempty list has at least one slot, so its first offset
            // (the table size) is a positive multiple of W.
            if (first == 0 || first % W != 0 || first > span)
               return codec_fail("pssz: invalid first list offset",
                                 static_cast<std::uint32_t>(pos), "pssz");
            const std::size_t n = first / W;
            if (span < n * W)
               return codec_fail("pssz: list offset table truncated",
                                 static_cast<std::uint32_t>(pos), "pssz");
            std::uint32_t prev = first;
            for (std::size_t i = 1; i < n; ++i)
            {
               std::uint32_t off_i = read_offset<W>(src, pos + i * W);
               if (off_i < prev || off_i > span)
                  return codec_fail("pssz: list offset out of range",
                                    static_cast<std::uint32_t>(pos + i * W),
                                    "pssz");
               prev = off_i;
            }
            for (std::size_t i = 0; i < n; ++i)
            {
               std::uint32_t off_i = read_offset<W>(src, pos + i * W);
               std::uint32_t stop  = (i + 1 < n)
                                        ? read_offset<W>(src, pos + (i + 1) * W)
                                        : span;
               auto st = validate_value<W, Auto, E, EA>(src, pos + off_i, pos + stop,
                                                   depth + 1, flags);
               if (!st.ok()) return st;
            }
            return codec_ok();
         }
      }

      // EA: the carrier of one element.
      template <std::size_t W, bool Auto, typename E, std::size_t N, typename EA = no_ann>
      codec_status validate_array_payload(std::span<const char> src,
                                          std::size_t            pos,
                                          std::size_t            end,
                                          std::size_t            depth,
                                          validate_flags* flags) noexcept
      {
         if (pos > end || end > src.size())
            return codec_fail("pssz: array span out of bounds",
                              static_cast<std::uint32_t>(pos), "pssz");
         if constexpr (N == 0)
            if (pos != end)
               return codec_fail("pssz: zero-count array payload must be empty", 0, "pssz");
         if constexpr (is_fixed_v<E>)
         {
            constexpr std::size_t esz = fixed_size_of<E>();
            if (end - pos != N * esz)
               return codec_fail("pssz: array span does not match its fixed size",
                                 static_cast<std::uint32_t>(pos), "pssz");
            if constexpr ((std::is_arithmetic_v<E> && !std::is_same_v<E, bool>) ||
                          (std::is_enum_v<E> && !::psio::has_invariant_v<E>))
            {
               if constexpr (N > 0)
                  if (depth + 1 > kMaxValidationDepth)
                     return codec_fail("pssz: max depth exceeded",
                                       static_cast<std::uint32_t>(pos), "pssz");
            }
            else
            {
               for (std::size_t i = 0; i < N; ++i)
               {
                  auto st = validate_value<W, Auto, E>(src, pos + i * esz,
                                                  pos + (i + 1) * esz,
                                                  depth + 1, flags);
                  if (!st.ok()) return st;
               }
            }
            return codec_ok();
         }
         else
         {
            if constexpr (N == 0)
               return codec_ok();
            if (end - pos < N * W)
               return codec_fail("pssz: array offset table truncated",
                                 static_cast<std::uint32_t>(pos), "pssz");
            if (!wire_span_fits(end - pos))
               return codec_fail("pssz: variable payload exceeds32-bit address space", 0, "pssz");
            const std::uint32_t span =
               static_cast<std::uint32_t>(end - pos);
            const std::uint32_t first = read_offset<W>(src, pos);
            if (first != N * W || first > span)
               return codec_fail("pssz: invalid array first offset",
                                 static_cast<std::uint32_t>(pos), "pssz");
            std::uint32_t prev = first;
            for (std::size_t i = 1; i < N; ++i)
            {
               std::uint32_t off_i = read_offset<W>(src, pos + i * W);
               if (off_i < prev || off_i > span)
                  return codec_fail("pssz: array offset out of range",
                                    static_cast<std::uint32_t>(pos + i * W),
                                    "pssz");
               prev = off_i;
            }
            for (std::size_t i = 0; i < N; ++i)
            {
               std::uint32_t off_i = read_offset<W>(src, pos + i * W);
               std::uint32_t stop  = (i + 1 < N)
                                        ? read_offset<W>(src, pos + (i + 1) * W)
                                        : span;
               auto st = validate_value<W, Auto, E, EA>(src, pos + off_i, pos + stop,
                                                   depth + 1, flags);
               if (!st.ok()) return st;
            }
            return codec_ok();
         }
      }

      template <std::size_t W, std::size_t MaxN>
      codec_status validate_bitlist_payload(std::span<const char> src,
                                            std::size_t            pos,
                                            std::size_t            end) noexcept
      {
         if (pos >= end || end > src.size())
            return codec_fail("pssz: bitlist span out of bounds",
                              static_cast<std::uint32_t>(pos), "pssz");
         // The delimiter bit lives in the final byte, so that byte is never
         // zero in a canonical bitlist; trailing zero bytes are rejected.
         const std::size_t span = end - pos;
         const std::uint8_t lb = static_cast<std::uint8_t>(src[end - 1]);
         if (lb == 0)
            return codec_fail("pssz: bitlist missing delimiter",
                              static_cast<std::uint32_t>(pos), "pssz");
         int hi = 31 - __builtin_clz(static_cast<unsigned int>(lb));
         std::size_t bits =
            (span - 1) * 8 + static_cast<std::size_t>(hi);
         if (bits > MaxN)
            return codec_fail("pssz: bitlist bit_count exceeds bound",
                              static_cast<std::uint32_t>(pos), "pssz");
         return codec_ok();
      }

      // Length (bytes of a string, elements of a list) of an already
      // validated member payload, checked against the member's
      // length_bound. The bound looks through std::optional, as width
      // inference does (max_size.hpp); it constrains strings and lists
      // only, every other shape has no length to check.
      template <std::size_t LegacyW, bool Auto, typename F, typename A = no_ann>
      codec_status check_member_length_bound(
         std::span<const char> src, std::size_t pos, std::size_t end,
         const ::psio::length_bound& lb,
         const char* message = "pssz: member length_bound violated") noexcept
      {
         if constexpr (is_std_optional_v<F>)
         {
            using V = typename F::value_type;
            if constexpr (!optional_uses_selector_v<V>)
            {
               if (pos == end) return codec_ok();
               return check_member_length_bound<LegacyW, Auto, V, A>(src, pos, end, lb, message);
            }
            else
            {
               if (pos == end || src[pos] == 0) return codec_ok();
               return check_member_length_bound<LegacyW, Auto, V, A>(src, pos + 1, end, lb,
                                                                     message);
            }
         }
         else if constexpr (is_nested_v<F>)
         {
            // A nested member's length is its byte count.
            const std::size_t count = end - pos;
            if ((lb.max && count > *lb.max) || (lb.exact && count != *lb.exact) ||
                (lb.min && count < *lb.min))
               return codec_fail(message, static_cast<std::uint32_t>(pos), "pssz");
            return codec_ok();
         }
         else if constexpr (std::is_same_v<F, std::string> || is_utf8_string_v<F> ||
                            is_std_vector_v<F> || is_assoc_v<F> || is_bounded_v<F>)
         {
            std::size_t count = 0;
            if constexpr (std::is_same_v<F, std::string> || is_utf8_string_v<F>)
               count = end - pos;
            else
            {
               using E = typename F::value_type;
               if constexpr (is_zero_fixed_v<E>)
                  count = 0;
               else if constexpr (is_fixed_v<E>)
                  count = (end - pos) / fixed_size_of<E>();
               else
               {
                  // The list's own table width at this position.
                  constexpr std::size_t W = [] {
                     if constexpr (Auto) return width_for<F, A>();
                     else return LegacyW;
                  }();
                  count = pos == end ? 0 : read_offset<W>(src, pos) / W;
               }
            }
            if ((lb.max && count > *lb.max) || (lb.exact && count != *lb.exact) ||
                (lb.min && count < *lb.min))
               return codec_fail(message, static_cast<std::uint32_t>(pos), "pssz");
            return codec_ok();
         }
         else
            return codec_ok();
      }

      // ── Exact-schema (strict) validation: the in-place checks ────────────
      //
      // validate_strict accepts the bytes b of a T exactly when
      // encode(decode(b)) == b (and the semantic specs hold). The structural
      // walk already pins the layout of every shape it knows — one header
      // per record, offsets that start at the fixed region and delimit
      // contiguous payloads up to the end of the span, pruned trailing
      // optionals, one spelling of None, bool / selector / unused-bit values,
      // ascending map / set keys, this type's offset widths — so for those
      // the bytes are their own re-encoding and nothing is materialized.
      // What the walk cannot see is user code: an adapter (of the type, or
      // named by a member's as<Tag>), whose decode may read spellings its
      // encode does not write, and a map / set container whose comparator or
      // equality may merge keys the encoding distinguishes. Those leaves —
      // and only those — are decoded and encoded again here, each from its
      // own span.

      [[gnu::cold]] inline codec_status noncanonical() noexcept
      {
         return codec_fail("pssz: noncanonical encoding", 0, "pssz");
      }

      // User code (an adapter, a constructor, a comparator) that throws on
      // bytes its own validate accepted is a failed status where the
      // compiler has exceptions.
      template <typename Body>
      codec_status exact_guarded(Body&& body) noexcept
      {
#if defined(__cpp_exceptions)
         try
         {
            return body();
         }
         catch (...)
         {
            return codec_fail("pssz: decode failed during validate_strict", 0, "pssz");
         }
#else
         return body();
#endif
      }

      // A type with no node below it that the spec walk could reach:
      // validate_flags::spec_reach is left as the node above set it.
      template <typename T>
      inline constexpr bool spec_reach_leaf_v =
         ::psio::format_should_dispatch_adapter_v<::psio::pssz, T> || is_nested_v<T> ||
         std::is_arithmetic_v<T> || std::is_enum_v<T> || std::is_same_v<T, std::string> ||
         is_utf8_string_v<T> || is_bitlist_v<T> || is_bitvector_v<T>;

      // validate_flags::spec_reach of the nodes directly below a T that was
      // itself reached with `reach`: the recursion of
      // detail::vstrict::recurse_into, in the order validate_shape dispatches.
      template <typename T>
      constexpr std::uint8_t spec_reach_below(std::uint8_t reach) noexcept
      {
         namespace vs = ::psio::detail::vstrict;
         if constexpr (::psio::format_should_dispatch_adapter_v<::psio::pssz, T> ||
                       is_psio_box_v<T>)
            return 0;
         else if constexpr (::psio::is_transparent_v<T>)
            return (reach != 0 && ::psio::Reflected<T>) ? 1 : 0;
         else if constexpr (is_nested_v<T>)
            return 0;
         else if constexpr (is_assoc_v<T>)
            return reach == 0 ? 0 : (::psio::detail::is_map_v<T> ? 2 : 1);
         else if constexpr (is_bounded_v<T>)
            return 0;
         else if constexpr (is_std_vector_v<T>)
         {
            using E = typename T::value_type;
            return (reach != 0 &&
                    (::psio::Reflected<E> || vs::is_std_vector<E>::value ||
                     vs::is_std_optional<E>::value || vs::is_std_variant<E>::value))
                      ? 1
                      : 0;
         }
         else if constexpr (is_std_optional_v<T> || is_std_variant_v<T>)
            return reach != 0 ? 1 : 0;
         else if constexpr (Record<T>)
         {
            if constexpr (::psio::Reflected<T> && !is_std_tuple_v<T>)
               return reach != 0 ? 1 : 0;
            else
               return reach == 2 ? 1 : 0;  // the entry of a map
         }
         else
            return 0;
      }

      // Whether the spec walk runs a check on member I of the reflected T
      // that the structural walk (carrier FA at the member) has not made.
      template <typename T, std::size_t I, typename FA>
      consteval bool member_has_exact_specs() noexcept
      {
         namespace vs = ::psio::detail::vstrict;
         using R      = ::psio::reflect<T>;
         using F      = typename R::template member_type<I>;
         using specs_t = std::remove_cvref_t<
            decltype(::psio::effective_annotations_for<T, F, R::template member_pointer<I>>::value)>;
         if constexpr (std::is_same_v<F, std::string>)
         {
            if constexpr (!std::is_same_v<FA, no_ann>)
            {
               if constexpr (ann::has_utf8_v<FA>)
                  return vs::has_span_spec_v<specs_t, ::psio::utf8_spec>;
               else
                  return vs::has_span_spec_v<specs_t>;
            }
            else
               return vs::has_span_spec_v<specs_t>;
         }
         else if constexpr (vs::is_std_vector<F>::value)
            return std::is_same_v<typename F::value_type, std::string> &&
                   vs::has_element_span_spec_v<specs_t>;
         else
            return false;
      }

      // Whether anything at or below a T asks whether the spec walk reaches
      // it: a member with a spec to run, a member written through as<Tag>,
      // a reflected type with a binary adapter. A walk of a type without
      // one (most types) does not track validate_flags::spec_reach at all.
      // (A depth-first search of the type graph; Seen closes its cycles. A
      // nested value starts a walk of its own.)
      template <typename T, typename... Seen>
      consteval bool has_spec_consumer() noexcept
      {
         if constexpr ((std::is_same_v<T, Seen> || ...))
            return false;
         else if constexpr (::psio::is_source_v<T>)
            return has_spec_consumer<::psio::wire_type_t<T>, Seen..., T>();
         else if constexpr (::psio::format_should_dispatch_adapter_v<::psio::pssz, T>)
            return ::psio::Reflected<T>;
         else if constexpr (is_psio_box_v<T>)
            return has_spec_consumer<typename is_psio_box<T>::elem, Seen..., T>();
         else if constexpr (::psio::is_transparent_v<T>)
         {
            if constexpr (::psio::Reflected<T>)
               return member_has_exact_specs<T, 0, no_ann>() ||
                      has_spec_consumer<::psio::transparent_inner_t<T>, Seen..., T>();
            else
               return has_spec_consumer<::psio::transparent_inner_t<T>, Seen..., T>();
         }
         else if constexpr (is_nested_v<T>)
            return false;
         else if constexpr (::psio::detail::is_map_v<T>)
            return has_spec_consumer<::psio::detail::assoc_key_t<T>, Seen..., T>() ||
                   has_spec_consumer<typename T::mapped_type, Seen..., T>();
         else if constexpr (::psio::detail::is_set_v<T>)
            return has_spec_consumer<::psio::detail::assoc_key_t<T>, Seen..., T>();
         else if constexpr (is_bounded_v<T> || is_std_vector_v<T> || is_std_array_v<T> ||
                            is_std_optional_v<T>)
            return has_spec_consumer<typename T::value_type, Seen..., T>();
         else if constexpr (is_std_variant_v<T>)
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               return (has_spec_consumer<std::variant_alternative_t<Is, T>, Seen..., T>() || ...);
            }(std::make_index_sequence<std::variant_size_v<T>>{});
         else if constexpr (Record<T>)
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               using R = record_traits<T>;
               return (([] {
                          if constexpr (::psio::has_as_override_v<
                                           typename record_member_annotations<T, Is>::value_t>)
                             return true;
                          else if constexpr (::psio::Reflected<T> && !is_std_tuple_v<T>)
                             return member_has_exact_specs<T, Is, field_ann<T, no_ann, Is>>() ||
                                    has_spec_consumer<typename R::template member_type<Is>,
                                                      Seen..., T>();
                          else
                             return has_spec_consumer<typename R::template member_type<Is>,
                                                      Seen..., T>();
                       }()) ||
                       ...);
            }(std::make_index_sequence<record_traits<T>::member_count>{});
         else
            return false;
      }

      // The (span) specs the spec walk runs on member I of the reflected T
      // — those of a std::string member on its characters, the element_spec
      // children of a std::vector<std::string> member on each element — on
      // the member's bytes [pos, end), which the structural walk accepted.
      template <std::size_t LegacyW, bool Auto, typename T, std::size_t I, typename FA>
      codec_status exact_member_specs(std::span<const char> src, std::size_t pos,
                                      std::size_t end) noexcept
      {
         namespace vs = ::psio::detail::vstrict;
         using R      = ::psio::reflect<T>;
         using F      = typename R::template member_type<I>;
         using EA = ::psio::effective_annotations_for<T, F, R::template member_pointer<I>>;
         if constexpr (std::is_same_v<F, std::string>)
         {
            // A utf8 the carrier states was checked by check_position.
            constexpr bool utf8_done = [] {
               if constexpr (!std::is_same_v<FA, no_ann>) return ann::has_utf8_v<FA>;
               else return false;
            }();
            using Skip = std::conditional_t<utf8_done, ::psio::utf8_spec, void>;
            return vs::run_specs_except<Skip>(
               std::span<const char>(src.data() + pos, end - pos), EA::value);
         }
         else if constexpr (vs::is_std_vector<F>::value)
         {
            if (pos == end)
               return codec_ok();
            // The list's own table width at this position.
            constexpr std::size_t W = [] {
               if constexpr (Auto) return width_for<F, FA>();
               else return LegacyW;
            }();
            const std::size_t n = read_offset<W>(src, pos) / W;
            for (std::size_t i = 0; i < n; ++i)
            {
               const std::size_t begin = pos + read_offset<W>(src, pos + i * W);
               const std::size_t stop =
                  i + 1 < n ? pos + read_offset<W>(src, pos + (i + 1) * W) : end;
               if (auto st = vs::run_element_specs(
                      std::span<const char>(src.data() + begin, stop - begin), EA::value);
                   !st.ok())
                  return st;
            }
            return codec_ok();
         }
         else
            return codec_ok();
      }

      // A value of a type with a binary adapter, from a payload the
      // adapter's validate accepted: its specs (when the spec walk reaches
      // it) and that the adapter writes these bytes for it.
      template <typename T>
      [[gnu::noinline]] codec_status exact_adapter_value(std::span<const char> payload,
                                                         bool specs) noexcept
      {
         return exact_guarded([&]() -> codec_status {
            using Proj    = ::psio::adapter<std::remove_cvref_t<T>, ::psio::binary_category>;
            const T value = Proj::decode(payload);
            if constexpr (::psio::Reflected<T>)
            {
               if (specs)
                  if (auto st = ::psio::validate_specs_on_value(value); !st.ok())
                     return st;
            }
            else
               (void)specs;
            if (Proj::packsize(value) != payload.size())
               return noncanonical();
            sink_t again;
            Proj::encode(value, again);
            if (again.size() != payload.size() ||
                (!again.empty() && std::memcmp(again.data(), payload.data(), again.size()) != 0))
               return noncanonical();
            return codec_ok();
         });
      }

      // Member I of record T, written through the adapter its as<Tag> names,
      // from a payload that adapter's validate accepted. `depth`: the node
      // depth of the member, counted from the root of this walk.
      template <typename T, std::size_t I>
      [[gnu::noinline]] codec_status exact_as_member(std::span<const char> payload, bool specs,
                                                     std::size_t depth) noexcept
      {
         return exact_guarded([&]() -> codec_status {
            using F    = typename record_traits<T>::template member_type<I>;
            using eff  = typename record_member_annotations<T, I>::value_t;
            using Proj = ::psio::adapter<std::remove_cvref_t<F>, ::psio::adapter_tag_of_t<eff>>;
            using D    = std::remove_cvref_t<decltype(record_member<I>(std::declval<T&>()))>;
            D value{};
            value = Proj::decode(payload);
            if constexpr (::psio::Reflected<T> && !is_std_tuple_v<T>)
            {
               if (specs)
                  if (auto st = ::psio::detail::vstrict::validate_field_value<T, I>(value);
                      !st.ok())
                     return st;
            }
            else
               (void)specs;
            if (!check_encode_depth_impl(value, depth, {}).ok())
               return noncanonical();
            if (Proj::packsize(value) != payload.size())
               return noncanonical();
            sink_t again;
            Proj::encode(value, again);
            if (again.size() != payload.size() ||
                (!again.empty() && std::memcmp(again.data(), payload.data(), again.size()) != 0))
               return noncanonical();
            return codec_ok();
         });
      }

      // The materializing check, for one subtree the in-place walk cannot
      // decide: the value of [pos, end) is decoded, and its encoding must be
      // these bytes. `depth`: the node depth of the value, counted from the
      // root of this walk.
      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      [[gnu::noinline]] codec_status exact_roundtrip(std::span<const char> src, std::size_t pos,
                                                     std::size_t end, std::size_t depth) noexcept
      {
         return exact_guarded([&]() -> codec_status {
            const T decoded = decode_value<LegacyW, Auto, T, A>(src, pos, end);
            if (!check_encode_depth_impl(decoded, depth, {}).ok())
               return noncanonical();
            size_check        check;
            const std::size_t size =
               size_of_v<LegacyW, Auto, T, A, size_check*>(decoded, &check);
            if (check.failure || size != end - pos)
               return noncanonical();
            std::vector<char>       canonical(size);
            ::psio::fast_buf_stream sink(canonical.data(), canonical.size());
            encode_value<LegacyW, Auto, T, ::psio::fast_buf_stream, A>(decoded, sink);
            if (size != 0 && std::memcmp(canonical.data(), src.data() + pos, size) != 0)
               return noncanonical();
            return codec_ok();
         });
      }

      template <std::size_t W, bool Auto, Record T, typename A, std::size_t... Is>
      codec_status validate_record(std::span<const char> src,
                                   std::size_t            pos,
                                   std::size_t            end,
                                   std::index_sequence<Is...> seq,
                                   std::size_t            depth,
                                   validate_flags* flags) noexcept
      {
         using R = record_traits<T>;
         // A record of plain numbers (every member an integer, a float or an
         // enum without an invariant: no byte pattern is invalid) written
         // in full is valid exactly when its frame has the type's size:
         // one compare instead of a walk over the fields. Every other frame
         // of such a type — short, long, with appended slots — takes the
         // general path below, so the outcomes are the same.
         if constexpr (((leaf_number_v<typename R::template member_type<Is>> &&
                         !::psio::has_as_override_v<
                            typename record_member_annotations<T, Is>::value_t>) &&
                        ... && (sizeof...(Is) > 0)))
         {
            constexpr std::size_t known = (fixed_size_of<typename R::template member_type<Is>>() +
                                           ... + std::size_t{0});
            constexpr std::size_t header = ::psio::is_dwnc_v<T> ? 0 : W;
            if (pos <= end && end <= src.size() && end - pos == header + known &&
                (header == 0 || read_offset<W>(src, pos) == known) &&
                depth + 1 <= kMaxValidationDepth)
               return codec_ok();
         }
         constexpr auto layout = record_layout<W, T>(seq);
         std::array<::psio::detail::pssz_field_span, R::member_count> spans{};
         bool unknown = false;
         // Resolves the frame from the writer's header: rejects a header
         // that exceeds the frame, cuts a known slot or omits a required
         // field; checks offsets are monotone, in bounds and start at the
         // fixed region; accepts pruned trailing optionals and unknown
         // appended optional slots.
         auto status = ::psio::detail::pssz_record_spans_inline<W>(
            src, pos, end, ::psio::is_dwnc_v<T>, layout, spans, unknown);
         if (!status.ok()) return status;
         if constexpr (!is_fixed_v<T>)
            if (!wire_span_fits(end - pos - (::psio::is_dwnc_v<T> ? 0 : W)))
               return codec_fail("pssz: variable payload exceeds32-bit address space", 0, "pssz");
         if (record_has_unpruned_tail<T>(src, spans, unknown, seq))
            return codec_fail("pssz: trailing absent optional field was not pruned",
                              static_cast<std::uint32_t>(pos), "pssz");
         if (flags) flags->has_unknown |= unknown;
         (
            ([&]
             {
                if (!status.ok() || !spans[Is].present) return;
                using F = typename R::template member_type<Is>;
                using eff =
                   typename record_member_annotations<T, Is>::value_t;
                if constexpr (::psio::has_as_override_v<eff>)
                {
                   if (depth >= kMaxValidationDepth)
                      status = codec_fail("pssz: max depth exceeded", 0, "pssz");
                   else
                   {
                      using Proj = ::psio::adapter<
                         std::remove_cvref_t<F>, ::psio::adapter_tag_of_t<eff>>;
                      const std::span<const char> payload(
                         src.data() + spans[Is].begin,
                         spans[Is].end - spans[Is].begin);
                      status = flags && flags->exact ? Proj::validate_strict(payload)
                                                     : Proj::validate(payload);
                      // Exact-schema mode: the adapter also writes these
                      // bytes for the value it reads from them.
                      if (status.ok() && exact_in_place(flags))
                         status = exact_as_member<T, Is>(
                            payload, flags->spec_reach != 0,
                            depth + 1 - flags->base_depth);
                   }
                }
                else
                {
                   // The member's declared annotations are part of its
                   // type: validate_value checks the length_bound / utf8 of
                   // its carrier at every position it reaches.
                   status = validate_value<W, Auto, F, field_ann<T, A, Is>>(
                      src, spans[Is].begin, spans[Is].end, depth + 1,
                      flags);
                   // sorted / unique / unique_keys compare the elements'
                   // keys: checked on the member materialised from exactly
                   // this span (as an invariant is), once its structure and
                   // bounds have been accepted.
                   if constexpr (ann::has_order_specs_deep_v<eff>)
                      if constexpr (ann::has_value_checks_v<std::remove_cvref_t<F>, eff>)
                         if (status.ok())
                            status = ::psio::check_member_annotations(
                               decode_value<W, Auto, F, field_ann<T, A, Is>>(
                                  src, spans[Is].begin, spans[Is].end),
                               record_member_annotations<T, Is>::value,
                               "pssz: member length_bound violated", "pssz");
                   // Exact-schema mode: the member's semantic specs, on its
                   // bytes, where the spec walk reaches this record.
                   if constexpr (::psio::Reflected<T> && !is_std_tuple_v<T>)
                      if constexpr (member_has_exact_specs<T, Is, field_ann<T, A, Is>>())
                         if (status.ok() && flags && flags->exact && flags->spec_reach != 0)
                            status = exact_member_specs<W, Auto, T, Is, field_ann<T, A, Is>>(
                               src, spans[Is].begin, spans[Is].end);
                }
             }()),
            ...);
         return status;
      }

      // Every value is validated through here: the structural walk of
      // validate_shape, then — for a type that has one, and only then — its
      // invariant (invariant.hpp) on the value materialised from exactly
      // this span. The nested values were validated the same way by the
      // walk, so invariants run innermost first, for every shape the walk
      // knows.
      // What the carrier states for this position itself, on a span the
      // structural walk has accepted: its length_bound (bytes of a string,
      // elements of a list) and utf8. A std::optional is looked through: its
      // payload is checked when the walk reaches it with the same carrier.
      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      codec_status check_position(std::span<const char> src, std::size_t pos,
                                  std::size_t end) noexcept
      {
         if constexpr (!std::is_same_v<A, no_ann> && !is_std_optional_v<T>)
         {
            if constexpr (ann::has_length_bound_v<A>)
               if (auto st = check_member_length_bound<LegacyW, Auto, T, A>(
                      src, pos, end, std::get<::psio::length_bound>(A::value));
                   !st.ok())
                  return st;
            if constexpr (ann::has_utf8_v<A> && std::is_same_v<T, std::string>)
               return ::psio::utf8_spec::validate(
                  std::span<const char>(src.data() + pos, end - pos));
         }
         return codec_ok();
      }

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      [[gnu::always_inline]] inline codec_status validate_value_body(
         std::span<const char> src, std::size_t pos, std::size_t end, std::size_t depth,
         validate_flags* flags) noexcept
      {
         // The common case — no annotation at this position, no invariant —
         // is the structural walk and nothing after it.
         if constexpr (std::is_same_v<A, no_ann> && !::psio::has_invariant_v<T>)
            return validate_shape<LegacyW, Auto, T, A>(src, pos, end, depth, flags);
         else
         {
            if (auto st = validate_shape<LegacyW, Auto, T, A>(src, pos, end, depth, flags);
                !st.ok())
               return st;
            if constexpr (!std::is_same_v<A, no_ann>)
               if (auto st = check_position<LegacyW, Auto, T, A>(src, pos, end); !st.ok())
                  return st;
            if constexpr (::psio::has_invariant_v<T>)
               return ::psio::check_invariant(decode_value<LegacyW, Auto, T, A>(src, pos, end));
            else
               return codec_ok();
         }
      }

      // Exact-schema mode, a node that has nodes below it: whether the spec
      // walk reaches those is set for the walk of this node and put back
      // after it. Only for a type with something below it that asks
      // (has_spec_consumer): the walk of any other type is the plain one.
      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      codec_status validate_value_exact(std::span<const char> src, std::size_t pos,
                                        std::size_t end, std::size_t depth,
                                        validate_flags* flags) noexcept
      {
         const std::uint8_t reach = flags->spec_reach;
         flags->spec_reach        = spec_reach_below<T>(reach);
         auto st = validate_value_body<LegacyW, Auto, T, A>(src, pos, end, depth, flags);
         flags->spec_reach = reach;
         return st;
      }

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      codec_status validate_value(std::span<const char> src, std::size_t pos,
                                  std::size_t end,
                                  std::size_t depth,
                                  validate_flags* flags) noexcept
      {
         // A type that only refers to a value (a view, a string_view, a
         // tuple of references) is validated as what it is encoded as.
         if constexpr (::psio::is_source_v<T>)
            return validate_value<LegacyW, Auto, ::psio::wire_type_t<T>, A>(src, pos, end, depth,
                                                                         flags);
         else
         {
            if constexpr (!spec_reach_leaf_v<T>)
               if constexpr (has_spec_consumer<T>())
                  if (flags && flags->exact)
                     return validate_value_exact<LegacyW, Auto, T, A>(src, pos, end, depth, flags);
            return validate_value_body<LegacyW, Auto, T, A>(src, pos, end, depth, flags);
         }
      }

      template <std::size_t LegacyW, bool Auto, typename T, typename A>
      codec_status validate_shape(std::span<const char> src, std::size_t pos,
                                  std::size_t end,
                                  std::size_t depth,
                                  validate_flags* flags) noexcept
      {
         constexpr std::size_t W = [] {
            if constexpr (Auto) return width_for<T, A>();
            else return LegacyW;
         }();
         if (pos > end || end > src.size())
            return codec_fail("pssz: value span out of bounds", 0, "pssz");
         if (auto st = check_zero_fixed_span<T>(src, pos, end); !st.ok())
            return st;
         if constexpr (Auto)
         {
            if (auto cap = check_max_dynamic<T>(src.subspan(pos, end - pos)); !cap.ok())
               return cap;
            if constexpr (!fixed_caps_valid<T>())
               return codec_fail("pssz: fixed payload exceeds a declared maxDynamicData budget", 0, "pssz");
         }
         if (depth > kMaxValidationDepth)
            return codec_fail("pssz: max depth exceeded",
                              static_cast<std::uint32_t>(pos), "pssz");
         if constexpr (::psio::format_should_dispatch_adapter_v<
                          ::psio::pssz, T>)
         {
            using Proj = ::psio::adapter<std::remove_cvref_t<T>,
                                          ::psio::binary_category>;
            // Exact-schema mode (validate_strict) is the adapter's strict
            // check: what it says about its own canonical form.
            const std::span<const char> payload(src.data() + pos, end - pos);
            if (!(flags && flags->exact))
               return Proj::validate(payload);
            codec_status st;
            if constexpr (requires(std::span<const char> b) { Proj::validate_strict(b); })
               st = Proj::validate_strict(payload);
            else
               st = Proj::validate(payload);
            if (!st.ok() || !flags->in_place)
               return st;
            // ... and the adapter writes these bytes for the value it reads
            // from them (only this value is materialized).
            // (A leaf: spec_reach is still what the node above set for it.)
            return exact_adapter_value<T>(payload, flags->spec_reach != 0);
         }
         else if constexpr (is_psio_box_v<T>)
            return validate_value<W, Auto, typename is_psio_box<T>::elem, ann::cap_only<A>>(
               src, pos, end, depth, flags);
         else if constexpr (::psio::is_transparent_v<T>)
         {
            auto st = validate_value<W, Auto, ::psio::transparent_inner_t<T>,
                                     ann::transparent_ann<T, A>>(
               src, pos, end, depth, flags);
            // Exact-schema mode: the semantic specs of the one member.
            if constexpr (::psio::Reflected<T>)
               if constexpr (member_has_exact_specs<T, 0, ann::transparent_ann<T, A>>())
                  if (st.ok() && flags && flags->exact && flags->spec_reach != 0)
                     st = exact_member_specs<W, Auto, T, 0, ann::transparent_ann<T, A>>(
                        src, pos, end);
            return st;
         }
         else if constexpr (is_nested_v<T>)
            return ::psio::detail::nested_impl::pssz_validate<T>(
               src.subspan(pos, end - pos), depth, flags);
         else if constexpr (is_assoc_v<T>)
         {
            auto st = assoc_validate<W, Auto, T, A>(src, pos, end, depth, flags);
            // Exact-schema mode: a container that does not itself iterate
            // in key order may merge keys the encoding distinguishes.
            if constexpr (!::psio::detail::iterates_in_key_order_v<T>)
               if (st.ok() && exact_in_place(flags))
                  st = exact_assoc_distinct<W, Auto, T, A>(src, pos, end,
                                                           depth - flags->base_depth);
            return st;
         }
         else if constexpr (is_bounded_v<T>)
         {
            // The list, with this type's own table width.
            if (auto st = validate_vector_payload<W, Auto, typename T::value_type,
                                                  ann::element_ann<A>>(src, pos, end, depth, flags);
                !st.ok())
               return st;
            return check_member_length_bound<W, Auto, T, A>(
               src, pos, end,
               ::psio::length_bound{.max = static_cast<std::uint32_t>(T::max_size_value)},
               "pssz: bounded list exceeds its bound");
         }
         else if constexpr (is_fixed_v<T> && !Record<T>)
         {
            if (end - pos != fixed_size_of<T>())
               return codec_fail("pssz: fixed primitive span mismatch",
                                 static_cast<std::uint32_t>(pos), "pssz");
            // An enum is its underlying integer: every bit pattern of the
            // right size is valid (no enumerator-set check).
            if constexpr (std::is_same_v<T, bool>)
            {
               if (static_cast<unsigned char>(src[pos]) > 1)
                  return codec_fail("pssz: bool is not 0/1",
                                    static_cast<std::uint32_t>(pos), "pssz");
            }
            else if constexpr (is_std_array_v<T>)
               return validate_array_payload<W, Auto, typename T::value_type,
                                             std::tuple_size_v<T>>(
                  src, pos, end, depth, flags);
            else if constexpr (is_bitvector_v<T>)
            {
               if constexpr (T::size_value % 8 != 0)
                  if ((static_cast<unsigned char>(src[end - 1]) >>
                       (T::size_value % 8)) != 0)
                     return codec_fail("pssz: nonzero unused bitvector bits",
                                       static_cast<std::uint32_t>(pos), "pssz");
            }
            return codec_ok();
         }
         else if constexpr (is_bitlist_v<T>)
            return validate_bitlist_payload<W, T::max_size_value>(src, pos, end);
         else if constexpr (is_utf8_string_v<T>)
         {
            if (end - pos > T::max_size_value)
               return codec_fail("pssz: utf8_string exceeds its bound",
                                 static_cast<std::uint32_t>(pos), "pssz");
            return ::psio::utf8_spec::validate(
               std::span<const char>(src.data() + pos, end - pos));
         }
         else if constexpr (std::is_same_v<T, std::string>)
         {
            // A plain std::string is Vector(u8): any bytes, in every mode
            // (strict validation included: "strict" is exact-schema and
            // canonical, not "strings are text"). UTF-8 is checked where the
            // utf8 annotation is stated for the position (check_position:
            // every reader and the encoder) and by the utf8_string<N>
            // wrapper.
            return codec_ok();
         }
         else if constexpr (is_std_array_v<T>)
         {
            using E                 = typename T::value_type;
            constexpr std::size_t N = std::tuple_size<T>::value;
            return validate_array_payload<W, Auto, E, N, ann::element_ann<A>>(
               src, pos, end, depth, flags);
         }
         else if constexpr (is_std_vector_v<T>)
         {
            using E = typename T::value_type;
            return validate_vector_payload<W, Auto, E, ann::element_ann<A>>(
               src, pos, end, depth, flags);
         }
         else if constexpr (is_std_optional_v<T>)
         {
            using V = typename T::value_type;
            if constexpr (!optional_uses_selector_v<V>)
            {
               // Positive-minimum V: an empty span is None, anything else
               // is the bare encoding of V (exactly fixed_size_of<V> bytes
               // when V is fixed).
               const std::size_t span = end - pos;
               if (span == 0)
                  return codec_ok();
               if constexpr (is_fixed_v<V>)
                  if (span != fixed_size_of<V>())
                     return codec_fail("pssz: optional<fixed> span mismatch",
                                       static_cast<std::uint32_t>(pos), "pssz");
               return validate_value<W, Auto, V, A>(src, pos, end, depth + 1,
                                               flags);
            }
            else
            {
               // V can encode to zero bytes: 1-byte selector + payload.
               if (pos == end)
                  return codec_fail("pssz: optional<var> missing selector",
                                    static_cast<std::uint32_t>(pos), "pssz");
               const std::uint8_t sel =
                  static_cast<std::uint8_t>(src[pos]);
               if (sel == 0)
               {
                  if (end - pos != 1)
                     return codec_fail("pssz: None has trailing bytes",
                                       static_cast<std::uint32_t>(pos), "pssz");
                  return codec_ok();
               }
               if (sel != 1)
                  return codec_fail("pssz: optional selector not 0/1",
                                    static_cast<std::uint32_t>(pos), "pssz");
               return validate_value<W, Auto, V, A>(src, pos + 1, end, depth + 1,
                                               flags);
            }
         }
         else if constexpr (is_std_variant_v<T>)
         {
            if (pos >= end)
               return codec_fail("pssz: variant span out of bounds",
                                 static_cast<std::uint32_t>(pos), "pssz");
            const std::uint8_t sel =
               static_cast<std::uint8_t>(src[pos]);
            constexpr std::size_t NA = std::variant_size_v<T>;
            if (sel >= NA)
               return codec_fail("pssz: variant selector out of range",
                                 static_cast<std::uint32_t>(pos), "pssz");
            return [&]<std::size_t... Js>(std::index_sequence<Js...>) noexcept {
               codec_status err = codec_ok();
               const bool dispatched = (((sel == Js)
                    ? (err = validate_value<W, Auto,
                                std::variant_alternative_t<Js, T>,
                                ann::at_ann<A, Js>>(
                          src, pos + 1, end, depth + 1, flags),
                       true)
                    : false) ||
                ...);
               (void)dispatched;
               return err;
            }(std::make_index_sequence<NA>{});
         }
         else if constexpr (Record<T>)
         {
            using R = record_traits<T>;
            return validate_record<W, Auto, T, A>(
               src, pos, end, std::make_index_sequence<R::member_count>{},
               depth, flags);
         }
         else
         {
            PSIO_REJECT_MULTI_ASSOC("psio::pssz", T);
            // Not a run-time rejection: a type that has no encoding cannot
            // be validated, and saying "invalid bytes" for valid bytes of
            // the type the caller meant would be a wrong answer.
            static_assert(sizeof(T) == 0, "psio::pssz: unsupported type in validate");
            return codec_fail("pssz: unsupported type in validate",
                              static_cast<std::uint32_t>(pos), "pssz");
         }
      }

      // ── Throwing validation (native) / aborting (exception-disabled) ──────
      //
      // One walker defines the accepted set: the fail-fast entry point runs
      // the status validator and raises its error, so `validate` and
      // `validate_or_throw` cannot disagree about a frame.

      [[noreturn, gnu::cold]] inline void
      pssz_throw_fail(std::string_view msg, std::uint32_t off)
      {
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
         throw codec_exception{codec_error{msg, off, "pssz"}};
#else
         ::psio::codec_abort_without_exceptions(codec_error{msg, off, "pssz"});
#endif
      }

      template <std::size_t W, bool Auto, typename T>
      void validate_or_throw_value(std::span<const char> src,
                                   std::size_t pos, std::size_t end)
      {
         if (auto st = validate_value<W, Auto, T>(src, pos, end); !st.ok())
            [[unlikely]] status_failure(st);
      }

      // ── Exact-schema (strict) validation ──────────────────────────────────
      //
      // "Valid, canonical, and nothing the reader does not know": the bytes
      // are accepted exactly when they are the encoding of the value they
      // decode to, with no unknown optional suffix fields, and the value's
      // semantic specs hold.
      //
      // One walk over the bytes, in place: the structural validation in
      // exact mode. Unknown optional suffix fields are refused; a nested
      // value is checked the same way as its type; an adapter's payload is
      // put to its validate_strict and then decoded and encoded again (that
      // one value only — "the in-place checks" above); the semantic specs
      // run on the bytes of the members they are stated for. The value as a
      // whole is never built: beyond those leaves (and the members the
      // plain validator already materializes — a type with an invariant, a
      // member with sorted / unique / unique_keys, one map / set key at a
      // time) the walk uses the stack of its recursion, at most
      // kMaxValidationDepth nodes deep, and no heap.
      //
      // The same steps run in every build; nothing here needs exceptions.
      // Where the compiler has them, a throw from user code (an adapter, a
      // constructor) is a failed status.
      //
      // `depth`: the node depth of the value's root (nonzero for the bytes
      // of a nested value, which are checked by this same function).
      template <std::size_t W, bool Auto, typename T>
      codec_status validate_exact_value(std::span<const char> bytes,
                                        std::size_t depth = 0) noexcept
      {
         if (auto cap = check_max_dynamic<T>(bytes); !cap.ok())
            return cap;
         validate_flags flags{.has_unknown = false,
                              .exact       = true,
                              .spec_reach  = ::psio::Reflected<T> ? std::uint8_t{1}
                                                                  : std::uint8_t{0},
                              .base_depth  = depth,
                              .in_place    = true};
         auto st = validate_value<W, Auto, T>(bytes, 0, bytes.size(), depth, &flags);
         if (!st.ok())
            return st;
         if (flags.has_unknown)
            return codec_fail("pssz: unknown fields in exact validation", 0, "pssz");
         return codec_ok();
      }

   }  // namespace detail::pssz_impl

   // ── Format tags ───────────────────────────────────────────────────────────

   // ── Width selection ───────────────────────────────────────────────────
   //
   // pssz is one format tag. Its internal offset width (1, 2, or 4
   // bytes) is selected at compile time from the explicit type-level
   // `max_dynamic_data_v<T>` budget, when present. Without that promise,
   // `inferred_bound<T>()` provides a conservative bound inferred from the
   // fields' annotations, including full declared child budgets, with each
   // type's own header / slots / offset table counted at that type's own
   // width (max_size.hpp `fit`). A declared budget takes precedence in either
   // direction. A list (std::vector, psio::bounded, a map, a set) follows
   // the same rule for its offset table: 4 when unbounded, else the width
   // class of its own bound.
   //
   //   budget/bound ≤ 0xff   → W = 1
   //   budget/bound ≤ 0xffff → W = 2
   //   else / unbounded → W = 4
   //
   // This is a per-logical-type choice, independent of the enclosing type and
   // of a particular value's payload size. The explicit pssz_<W> compatibility
   // profile instead retains its original single W throughout recursion.

   namespace detail::pssz_impl
   {
      // A reflected record or an annotated tuple (a method's argument
      // tuple): a type whose width is its own wherever it appears. A plain
      // tuple / pair is not one: it has no name and takes the width of its
      // position.
      template <typename T>
      inline constexpr bool record_boundary_v =
         Record<T> && (!is_std_tuple_v<T> || requires { typename T::psio_annotated_tuple; });

      // The offset width of T at a position carrying A's annotations: of a
      // record's or tuple's header and member slots, of the offset table of
      // a list (std::vector, psio::bounded, a map, a set) or array of
      // variable elements. It is the width class of T's declared
      // maxDynamicData when it has one, else of the bound inferred for it
      // with the annotations of its position (max_size.hpp) — exactly the
      // bound the equivalent wrapper types would give. An unbounded type
      // (a plain std::vector, a record holding one) is 4 wide.
      template <typename T, typename A>
      consteval std::size_t width_for() noexcept
      {
         constexpr auto m = [] {
            std::optional<std::size_t> own;
            if constexpr (::psio::max_dynamic_data_v<T>.has_value())
               own = ::psio::max_dynamic_data_v<T>;
            else
               own = ::psio::detail::max_size_impl::max_field_with_annots<T>(A::value);
            // The cap of the enclosing record bounds everything beneath it
            // (docs/pssz-spec.md 3.6). A record keeps its own width
            // wherever it appears: the cap does not cross into one.
            if constexpr (!record_boundary_v<T>)
               if (A::cap != ann::no_cap && (!own || *own > A::cap))
                  own = A::cap;
            return own;
         }();
         if constexpr (m.has_value())
            return *m <= 0xFFu ? 1 : *m <= 0xFFFFu ? 2 : 4;
         else
            return 4;
      }
   }  // namespace detail::pssz_impl

   namespace detail::pssz_impl
   {
      // Whether every value nested in a T at a position carrying A has the
      // offset width its type alone gives it. A typed view (pssz_view.hpp)
      // re-selects widths from types, so it can address exactly such members.
      template <typename T, typename A>
      consteval bool widths_unchanged() noexcept
      {
         // Only a type that writes offsets has a width to compare: a list,
         // array, map or set of variable elements and a tuple / pair (a
         // reflected record's width is its own).
         if constexpr (std::is_same_v<A, no_ann>)
            return true;
         else if constexpr (is_psio_box_v<T>)
            return widths_unchanged<typename is_psio_box<T>::elem, ann::cap_only<A>>();
         else if constexpr (::psio::is_transparent_v<T>)
            return widths_unchanged<::psio::transparent_inner_t<T>, ann::transparent_ann<T, A>>();
         else if constexpr (is_std_optional_v<T>)
            return widths_unchanged<typename T::value_type, A>();
         else if constexpr (is_std_vector_v<T> || is_bounded_v<T> || is_std_array_v<T>)
            return (is_fixed_v<typename T::value_type> ||
                    width_for<T, A>() == width_for<T, no_ann>()) &&
                   widths_unchanged<typename T::value_type, ann::element_ann<A>>();
         else if constexpr (is_assoc_v<T>)
            return (is_fixed_v<::psio::detail::assoc_entry_t<T>> ||
                    width_for<T, A>() == width_for<T, no_ann>()) &&
                   widths_unchanged<::psio::detail::assoc_entry_t<T>, ann::entry_ann<T, A>>();
         else if constexpr (is_std_variant_v<T>)
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               return (widths_unchanged<std::variant_alternative_t<Is, T>, ann::at_ann<A, Is>>() &&
                       ...);
            }(std::make_index_sequence<std::variant_size_v<T>>{});
         else if constexpr (is_std_tuple_v<T> && !requires { typename T::psio_annotated_tuple; })
            return width_for<T, A>() == width_for<T, no_ann>() &&
                   []<std::size_t... Is>(std::index_sequence<Is...>) {
                      return (widths_unchanged<std::remove_const_t<std::tuple_element_t<Is, T>>,
                                               ann::at_ann<A, Is>>() &&
                              ...);
                   }(std::make_index_sequence<std::tuple_size_v<T>>{});
         else
            return true;
      }
   }  // namespace detail::pssz_impl

   namespace detail::pssz_impl
   {
      // A plain automatic-profile view: its bytes are the encoding of T
      // wherever the position's annotations change no width in T.
      template <std::size_t W, typename T, typename A>
      inline constexpr bool view_verbatim_v<::psio::pssz, W, true, T, A> =
         widths_unchanged<T, A>();
      // An explicit-width view: every offset in it is VW wide.
      template <std::size_t VW, std::size_t W, typename T, typename A>
      inline constexpr bool view_verbatim_v<::psio::pssz_<VW>, W, false, T, A> = VW == W;
   }  // namespace detail::pssz_impl

   template <typename T>
   consteval std::size_t auto_pssz_width() noexcept
   {
      // A declared budget is the lifetime wire-width promise for this logical
      // type. It stays authoritative even while current fields need less space.
      constexpr auto m = [] {
         if constexpr (::psio::max_dynamic_data_v<T>.has_value())
            return ::psio::max_dynamic_data_v<T>;
         else return ::psio::inferred_bound<T>();
      }();
      if constexpr (m.has_value())
      {
         if constexpr (*m <= 0xFFu)
            return 1;
         else if constexpr (*m <= 0xFFFFu)
            return 2;
         else
            return 4;
      }
      else
      {
         return 4;
      }
   }

   template <typename T>
   inline constexpr std::size_t auto_pssz_width_v = auto_pssz_width<T>();

   // ── A capped record holding a wider record ────────────────────────────
   //
   // The cap of a record bounds the lists, maps, tuples, ... beneath it, and
   // they take their offset width from it (docs/pssz-spec.md 3.6). A record
   // beneath it does not: a record's width is its own wherever it appears.
   // So a child record that is wider than its capped parent — an unbounded
   // Child (4-byte offsets) inside a parent capped at 255 — spends offset
   // bytes on a capacity it can never use there.
   //
   // `pssz_child_wider_than_cap_v<T>` is true when T has an explicit
   // maxDynamicData and a record (or method argument tuple) wider than the
   // cap's width class lies beneath it, with no other record in between.
   // The remedy is a maxDynamicData (or member bounds) on the child. It is a
   // query, not an error: such a type is valid, and a schema can check it
   // with
   //
   //   static_assert(!psio::pssz_child_wider_than_cap_v<Transfer>);
   namespace detail::pssz_impl
   {
      template <typename T>
      consteval bool holds_wider_record(std::size_t width) noexcept
      {
         if constexpr (is_psio_box_v<T>)
            return holds_wider_record<typename is_psio_box<T>::elem>(width);
         else if constexpr (::psio::format_should_dispatch_adapter_v<::psio::pssz, T> ||
                            is_nested_v<T>)
            return false;
         else if constexpr (::psio::is_transparent_v<T>)
            return holds_wider_record<::psio::transparent_inner_t<T>>(width);
         else if constexpr (is_assoc_v<T>)
            return holds_wider_record<::psio::detail::assoc_entry_t<T>>(width);
         else if constexpr (is_std_optional_v<T> || is_std_vector_v<T> || is_bounded_v<T> ||
                            is_std_array_v<T>)
            return holds_wider_record<typename T::value_type>(width);
         else if constexpr (is_std_variant_v<T>)
            return []<std::size_t... Is>(std::size_t w, std::index_sequence<Is...>) {
               return (holds_wider_record<std::variant_alternative_t<Is, T>>(w) || ...);
            }(width, std::make_index_sequence<std::variant_size_v<T>>{});
         else if constexpr (record_boundary_v<T>)
            return ::psio::auto_pssz_width<T>() > width;
         else if constexpr (is_std_tuple_v<T>)
            return []<std::size_t... Is>(std::size_t w, std::index_sequence<Is...>) {
               return (holds_wider_record<std::remove_const_t<std::tuple_element_t<Is, T>>>(w) ||
                       ...);
            }(width, std::make_index_sequence<std::tuple_size_v<T>>{});
         else
            return false;
      }
      template <typename T>
      consteval bool child_wider_than_cap() noexcept
      {
         if constexpr (!record_boundary_v<T> || has_binary_adapter_v<T>)
            return false;
         else if constexpr (!::psio::max_dynamic_data_v<T>.has_value())
            return false;
         else
            return []<std::size_t... Is>(std::index_sequence<Is...>) {
               const std::size_t width = ::psio::auto_pssz_width<T>();
               return ((!::psio::has_as_override_v<
                           typename record_member_annotations<T, Is>::value_t> &&
                        holds_wider_record<std::remove_cvref_t<
                           typename record_traits<T>::template member_type<Is>>>(width)) ||
                       ...);
            }(std::make_index_sequence<record_traits<T>::member_count>{});
      }
   }  // namespace detail::pssz_impl
   template <typename T>
   inline constexpr bool pssz_child_wider_than_cap_v =
      detail::pssz_impl::child_wider_than_cap<T>();

   // ── Evolution check ───────────────────────────────────────────────────
   //
   // `pssz_evolves_from<Old, New>` is true iff, under the automatic
   // (type-derived width) profile, New's reader reads EVERY value Old's
   // writer can produce, and Old's reader reads every value of New that is
   // also a value of Old's type (it reports appended fields as unknown, and
   // rejects a value that uses a bound New widened):
   //
   //   - New's fields are Old's fields, in order, followed only by plain
   //     optional fields (an appended field must own an offset slot and be
   //     able to be absent);
   //   - the two have the same offset width, at every depth. An optional
   //     field may not be added if it would change the type's width: an
   //     explicit maxDynamicData always rules, and without one the width
   //     falls back to the bound inferred from the fields, which an appended
   //     field can move. Reserve room with an explicit maxDynamicData to
   //     evolve;
   //   - DWNC status is unchanged, and a DWNC record does not gain fields;
   //   - member annotations (docs/pssz-spec.md 3.5, 7.5): a length bound
   //     may only widen — New's [min, max] contains Old's — and only while
   //     every width stays the same; utf8 is the same on both sides; sorted
   //     / unique / unique_keys are the same on both sides;
   //   - caps: New's maxDynamicData admits everything Old's writer can
   //     produce (at least Old's cap; or, when Old has none, at least Old's
   //     inferred bound); New has no more fields than Old's maxFields and
   //     does not raise it.
   //
   //   - a variant may gain alternatives at the end (docs/pssz-spec.md 7.5):
   //     New's alternatives are Old's, in order, each evolved by these
   //     rules, then new ones. A new alternative that is larger raises the
   //     variant's bound; it is refused when that moves the width of
   //     anything that holds the variant, as an appended field is.
   //
   // A prefix field may itself have evolved (a nested record, or a vector /
   // array / optional / variant of one) provided it meets the same rules and
   // keeps its own width and presence form. The wire carries no schema, so
   // this is a compile-time schema-upgrade check, e.g.
   //
   //   static_assert(psio::pssz_evolves_from<AccountV1, AccountV2>);
   namespace detail::pssz_impl
   {
      // `Seen`: the pairs of reflected types whose comparison is under way
      // on the path to this one. A type may contain itself (a record that
      // holds a list of itself, directly or through a variant of records
      // that hold it); the comparison of such a pair comes back to the pair,
      // and the answer there is "as far as the rest goes": the layouts
      // agree unless a member compared elsewhere on the way says otherwise.
      // (Asking the function for its own value while it is being evaluated
      // is not a constant expression, hence the list rather than plain
      // recursion; each revisit is a distinct specialization.)
      template <typename Old, typename New>
      struct evolve_pair
      {
      };
      template <typename Seen, typename Old, typename New>
      inline constexpr bool evolve_seen_v = false;
      template <typename... Ps, typename Old, typename New>
      inline constexpr bool evolve_seen_v<evolve_seen<Ps...>, Old, New> =
         (std::is_same_v<Ps, evolve_pair<Old, New>> || ...);
      template <typename Seen, typename Old, typename New>
      struct evolve_push;
      template <typename... Ps, typename Old, typename New>
      struct evolve_push<evolve_seen<Ps...>, Old, New>
      {
         using type = evolve_seen<Ps..., evolve_pair<Old, New>>;
      };

      template <typename Old, typename New, typename Seen = evolve_seen<>>
      consteval bool layout_evolves() noexcept;

      template <typename T, typename A>
      consteval bool widths_unchanged() noexcept;

      // ── What a member's annotations say, Old against New ────────────────
      //
      // The annotations of a member are part of its type (docs/pssz-spec.md
      // 3.5), so a revision is compatible only if, at the member and at every
      // position below it:
      //
      //   widths   every offset width is the same (annotation_widths_agree);
      //   bounds   everything Old's length bound admits, New's admits: the
      //            range [min, max] (exact<N> is [N, N]; no bound is
      //            [0, unbounded]) may only widen. A tightened bound makes
      //            the new reader reject records the old writer produced;
      //   utf8     the same on both sides: raw bytes are not UTF-8 text and
      //            a UTF-8 string is not arbitrary bytes;
      //   sorted / unique / unique_keys   the same on both sides.
      struct length_range
      {
         std::uint64_t min = 0;
         std::uint64_t max = ~std::uint64_t{0};
      };
      template <typename... Ss>
      consteval length_range length_range_of(const std::tuple<Ss...>& specs) noexcept
      {
         length_range r;
         if constexpr (::psio::has_spec_v<::psio::length_bound, std::tuple<Ss...>>)
         {
            const ::psio::length_bound lb = std::get<::psio::length_bound>(specs);
            if (lb.min) r.min = *lb.min;
            if (lb.max) r.max = *lb.max;
            if (lb.exact) r.min = r.max = *lb.exact;
         }
         return r;
      }
      template <typename TO, typename TN, typename SO, typename SN>
      consteval bool annotation_specs_evolve(const SO& so, const SN& sn) noexcept
      {
         if constexpr (is_std_optional_v<TO> && is_std_optional_v<TN>)
            return annotation_specs_evolve<typename TO::value_type, typename TN::value_type>(so,
                                                                                             sn);
         else
         {
            const length_range ro = length_range_of(so), rn = length_range_of(sn);
            if (rn.min > ro.min || rn.max < ro.max)
               return false;
            if (::psio::has_spec_v<::psio::utf8_spec, SO> != ::psio::has_spec_v<::psio::utf8_spec, SN>)
               return false;
            // (A map / set is ordered and unique by type, whatever container
            // holds it: std::map evolves into std::unordered_map.)
            if constexpr (!is_assoc_v<TO> || !is_assoc_v<TN>)
            {
               if (::psio::find_spec<::psio::sorted_spec>(so) !=
                   ::psio::find_spec<::psio::sorted_spec>(sn))
                  return false;
               if (::psio::has_spec_v<::psio::unique_keys_spec, SO> !=
                   ::psio::has_spec_v<::psio::unique_keys_spec, SN>)
                  return false;
            }
            if constexpr (ann::has_elements_v<TO> && ann::has_elements_v<TN>)
            {
               if constexpr (is_assoc_v<TO> && is_assoc_v<TN>)
                  return annotation_specs_evolve<::psio::detail::assoc_key_t<TO>,
                                                 ::psio::detail::assoc_key_t<TN>>(
                     ann::element_specs(so), ann::element_specs(sn));
               else if constexpr (!is_assoc_v<TO> && !is_assoc_v<TN>)
                  return annotation_specs_evolve<typename TO::value_type, typename TN::value_type>(
                     ann::element_specs(so), ann::element_specs(sn));
               else
                  return false;
            }
            else if constexpr (::psio::detail::is_map_v<TO> && ::psio::detail::is_map_v<TN>)
               return annotation_specs_evolve<::psio::detail::assoc_key_t<TO>,
                                              ::psio::detail::assoc_key_t<TN>>(
                         ann::key_specs(so), ann::key_specs(sn)) &&
                      annotation_specs_evolve<typename TO::mapped_type, typename TN::mapped_type>(
                         ann::value_specs(so), ann::value_specs(sn));
            else if constexpr (ann::is_tuple<TO>::value && ann::is_tuple<TN>::value)
            {
               if constexpr (std::tuple_size_v<TO> != std::tuple_size_v<TN>)
                  return false;
               else
                  return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                     return (annotation_specs_evolve<
                                std::remove_const_t<std::tuple_element_t<Is, TO>>,
                                std::remove_const_t<std::tuple_element_t<Is, TN>>>(
                                ann::at_specs<Is>(so), ann::at_specs<Is>(sn)) &&
                             ...);
                  }(std::make_index_sequence<std::tuple_size_v<TO>>{});
            }
            else if constexpr (is_std_variant_v<TO> && is_std_variant_v<TN>)
            {
               // Old's alternatives; what at<I>(...) says for an appended
               // one constrains no old value.
               if constexpr (std::variant_size_v<TN> < std::variant_size_v<TO>)
                  return false;
               else
                  return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                     return (annotation_specs_evolve<std::variant_alternative_t<Is, TO>,
                                                     std::variant_alternative_t<Is, TN>>(
                                ann::at_specs<Is>(so), ann::at_specs<Is>(sn)) &&
                             ...);
                  }(std::make_index_sequence<std::variant_size_v<TO>>{});
            }
            else
               return true;
         }
      }

      // Every offset width at and below a position is the same under the
      // two carriers. TO and TN have the same shape (layout_evolves holds).
      template <typename TO, typename AO, typename TN, typename AN>
      consteval bool annotation_widths_agree() noexcept
      {
         if constexpr (std::is_same_v<AO, no_ann> && std::is_same_v<AN, no_ann>)
            return true;  // the widths of the types, which layout_evolves compares
         else if constexpr (is_psio_box_v<TO> && is_psio_box_v<TN>)
            return annotation_widths_agree<typename is_psio_box<TO>::elem, ann::cap_only<AO>,
                                           typename is_psio_box<TN>::elem, ann::cap_only<AN>>();
         else if constexpr (::psio::is_transparent_v<TO> && ::psio::is_transparent_v<TN>)
            return annotation_widths_agree<::psio::transparent_inner_t<TO>,
                                           ann::transparent_ann<TO, AO>,
                                           ::psio::transparent_inner_t<TN>,
                                           ann::transparent_ann<TN, AN>>();
         else if constexpr (is_std_optional_v<TO> && is_std_optional_v<TN>)
            return annotation_widths_agree<typename TO::value_type, AO, typename TN::value_type,
                                           AN>();
         else if constexpr ((is_std_vector_v<TO> && is_std_vector_v<TN>) ||
                            (is_bounded_v<TO> && is_bounded_v<TN>) ||
                            (is_std_array_v<TO> && is_std_array_v<TN>))
            return (is_fixed_v<typename TO::value_type> ||
                    width_for<TO, AO>() == width_for<TN, AN>()) &&
                   annotation_widths_agree<typename TO::value_type, ann::element_ann<AO>,
                                           typename TN::value_type, ann::element_ann<AN>>();
         else if constexpr (is_assoc_v<TO> && is_assoc_v<TN>)
            return (is_fixed_v<::psio::detail::assoc_entry_t<TO>> ||
                    width_for<TO, AO>() == width_for<TN, AN>()) &&
                   annotation_widths_agree<::psio::detail::assoc_entry_t<TO>, ann::entry_ann<TO, AO>,
                                           ::psio::detail::assoc_entry_t<TN>,
                                           ann::entry_ann<TN, AN>>();
         else if constexpr (is_std_variant_v<TO> && is_std_variant_v<TN>)
         {
            // Old's alternatives (New may have appended some; fewer is not
            // an evolution, and layout_evolves says so).
            if constexpr (std::variant_size_v<TN> < std::variant_size_v<TO>)
               return false;
            else
               return []<std::size_t... Is>(std::index_sequence<Is...>) {
                  return (annotation_widths_agree<std::variant_alternative_t<Is, TO>,
                                                  ann::at_ann<AO, Is>,
                                                  std::variant_alternative_t<Is, TN>,
                                                  ann::at_ann<AN, Is>>() &&
                          ...);
               }(std::make_index_sequence<std::variant_size_v<TO>>{});
         }
         else if constexpr (is_std_tuple_v<TO> && is_std_tuple_v<TN> &&
                            !requires { typename TO::psio_annotated_tuple; } &&
                            !requires { typename TN::psio_annotated_tuple; })
            return width_for<TO, AO>() == width_for<TN, AN>() &&
                   []<std::size_t... Is>(std::index_sequence<Is...>) {
                      return (annotation_widths_agree<
                                 std::remove_const_t<std::tuple_element_t<Is, TO>>,
                                 ann::at_ann<AO, Is>,
                                 std::remove_const_t<std::tuple_element_t<Is, TN>>,
                                 ann::at_ann<AN, Is>>() &&
                              ...);
                   }(std::make_index_sequence<std::tuple_size_v<TO>>{});
         else
            return true;
      }

      // Field I of Old and of New: the same widths, and annotations New's
      // reader accepts every Old value under.
      template <Record Old, Record New, std::size_t I>
      consteval bool member_annotations_evolve() noexcept
      {
         using FO = typename record_traits<Old>::template member_type<I>;
         using FN = typename record_traits<New>::template member_type<I>;
         return annotation_widths_agree<FO, member_ann<Old, I>, FN, member_ann<New, I>>() &&
                annotation_specs_evolve<FO, FN>(record_member_annotations<Old, I>::value,
                                                record_member_annotations<New, I>::value);
      }

      // The caps of the two records (docs/pssz-spec.md 7.5).
      //   maxDynamicData: everything Old's writer can produce must fit New's
      //   cap — New's cap is at least Old's, or Old has none and its inferred
      //   bound fits. (The width is compared separately.)
      //   maxFields: Old's promise holds — New has no more fields than Old's
      //   cap allows and does not raise the cap.
      template <Record Old, Record New>
      consteval bool record_caps_evolve() noexcept
      {
         constexpr auto new_cap = ::psio::max_dynamic_data_v<New>;
         if constexpr (new_cap.has_value())
         {
            constexpr auto old_limit = [] {
               if constexpr (::psio::max_dynamic_data_v<Old>.has_value())
                  return ::psio::max_dynamic_data_v<Old>;
               else
                  return ::psio::inferred_bound<Old>();
            }();
            if (!old_limit.has_value() || *old_limit > *new_cap)
               return false;
         }
         constexpr auto old_fields = ::psio::max_fields_v<Old>;
         if constexpr (old_fields.has_value())
         {
            if (record_traits<New>::member_count > *old_fields)
               return false;
            if (!::psio::max_fields_v<New>.has_value() || *::psio::max_fields_v<New> > *old_fields)
               return false;
         }
         return true;
      }

      template <Record Old, Record New, typename Seen>
      consteval bool record_evolves() noexcept
      {
         using RO = record_traits<Old>;
         using RN = record_traits<New>;
         constexpr std::size_t NO = RO::member_count;
         constexpr std::size_t NN = RN::member_count;
         if constexpr (is_std_tuple_v<Old> != is_std_tuple_v<New> ||
                       ::psio::is_dwnc_v<Old> != ::psio::is_dwnc_v<New> ||
                       has_binary_adapter_v<Old> || has_binary_adapter_v<New> || NN < NO)
            return false;
         else if constexpr (::psio::is_dwnc_v<Old> && NN != NO)
            return false;
         else
         {
            constexpr bool prefix = []<std::size_t... Is>(std::index_sequence<Is...>) {
               return ((::psio::has_as_override_v<
                           typename record_member_annotations<Old, Is>::value_t> ==
                           ::psio::has_as_override_v<
                              typename record_member_annotations<New, Is>::value_t> &&
                        (::psio::has_as_override_v<
                            typename record_member_annotations<Old, Is>::value_t>
                            ? std::is_same_v<typename RO::template member_type<Is>,
                                             typename RN::template member_type<Is>>
                            : (layout_evolves<typename RO::template member_type<Is>,
                                              typename RN::template member_type<Is>, Seen>() &&
                               member_annotations_evolve<Old, New, Is>()))) &&
                       ...);
            }(std::make_index_sequence<NO>{});
            constexpr bool suffix = []<std::size_t... Is>(std::index_sequence<Is...>) {
               return (omittable_field_v<New, NO + Is> && ...);
            }(std::make_index_sequence<NN - NO>{});
            return prefix && suffix && record_caps_evolve<Old, New>();
         }
      }

      // What the comparisons below a reflected type are made under: the
      // pair itself joins the list.
      template <typename Old, typename New, typename Seen>
      struct evolve_below
      {
         using type = Seen;
      };
      template <typename Old, typename New, typename Seen>
         requires(::psio::Reflected<Old> && ::psio::Reflected<New>)
      struct evolve_below<Old, New, Seen> : evolve_push<Seen, Old, New>
      {
      };

      template <typename Old, typename New, typename Seen>
      consteval bool layout_evolves() noexcept
      {
         using Below = typename evolve_below<Old, New, Seen>::type;
         if constexpr (std::is_same_v<Old, New>)
            return true;
         else if constexpr (evolve_seen_v<Seen, Old, New>)
            return true;   // a recursive type, back at itself
         else if constexpr (::psio::is_transparent_v<Old> || ::psio::is_transparent_v<New>)
         {
            // A transparent type keeps its identity: it evolves only from a
            // transparent type of the same name, as far as the members do.
            if constexpr (::psio::is_transparent_v<Old> && ::psio::is_transparent_v<New>)
               // ... and as far as the bounds of the member allow (they are
               // the type: member_annotations_evolve's rules).
               return ::psio::reflect<Old>::name == ::psio::reflect<New>::name &&
                      layout_evolves<::psio::transparent_inner_t<Old>,
                                     ::psio::transparent_inner_t<New>, Below>() &&
                      annotation_widths_agree<::psio::transparent_inner_t<Old>,
                                              ann::transparent_ann<Old, no_ann>,
                                              ::psio::transparent_inner_t<New>,
                                              ann::transparent_ann<New, no_ann>>() &&
                      annotation_specs_evolve<::psio::transparent_inner_t<Old>,
                                              ::psio::transparent_inner_t<New>>(
                         ::psio::transparent_member_annotations<Old>::value,
                         ::psio::transparent_member_annotations<New>::value);
            else
               return false;
         }
         else if constexpr (is_std_variant_v<Old> && is_std_variant_v<New>)
         {
            // docs/pssz-spec.md 7.5: alternatives may be appended. New's
            // alternatives are Old's, in order, each evolved by these same
            // rules, followed by any number of new ones (a variant has at
            // most 256: its selector is one byte, and the codecs refuse a
            // larger one at compile time). New's reader reads every value
            // Old's writer produced — the selector and the payload are
            // unchanged — and Old's reader rejects a value that holds an
            // alternative it does not know, exactly as it rejects any value
            // outside its type.
            //
            // A variant writes no offsets, so it has no width of its own to
            // compare (auto_pssz_width of a variant is only the class of
            // its bound). An appended alternative can raise that bound, 1 +
            // the largest alternative, and with it the width of what holds
            // the variant: a record, a tuple, an array, a bounded list or
            // map. Each of those compares its own width where it is
            // checked (the test just below this branch for a type,
            // annotation_widths_agree for an annotated position), so a
            // larger alternative that moves an enclosing width is refused
            // there, as an appended field is.
            if constexpr (std::variant_size_v<New> < std::variant_size_v<Old>)
               return false;
            else
               return []<std::size_t... Is>(std::index_sequence<Is...>) {
                  return (layout_evolves<std::variant_alternative_t<Is, Old>,
                                         std::variant_alternative_t<Is, New>, Below>() &&
                          ...);
               }(std::make_index_sequence<std::variant_size_v<Old>>{});
         }
         else if constexpr (::psio::auto_pssz_width<Old>() != ::psio::auto_pssz_width<New>() ||
                            is_fixed_v<Old> != is_fixed_v<New>)
            return false;
         else if constexpr (is_psio_box_v<Old> && is_psio_box_v<New>)
            return layout_evolves<typename is_psio_box<Old>::elem,
                                  typename is_psio_box<New>::elem, Below>();
         else if constexpr (is_nested_v<Old> && is_nested_v<New>)
            return layout_evolves<typename is_nested<Old>::inner,
                                  typename is_nested<New>::inner, Below>();
         else if constexpr (is_assoc_v<Old> || is_assoc_v<New>)
            return assoc_evolves<Old, New, Below>();
         else if constexpr (is_std_optional_v<Old> && is_std_optional_v<New>)
            return optional_uses_selector_v<typename Old::value_type> ==
                      optional_uses_selector_v<typename New::value_type> &&
                   layout_evolves<typename Old::value_type, typename New::value_type, Below>();
         else if constexpr (is_std_vector_v<Old> && is_std_vector_v<New>)
            return layout_evolves<typename Old::value_type, typename New::value_type, Below>();
         else if constexpr (is_std_array_v<Old> && is_std_array_v<New>)
         {
            if constexpr (std::tuple_size_v<Old> != std::tuple_size_v<New>)
               return false;
            else
               return layout_evolves<typename Old::value_type, typename New::value_type, Below>();
         }
         else if constexpr (Record<Old> && Record<New>)
            return record_evolves<Old, New, Below>();
         else
            return false;
      }
   }  // namespace detail::pssz_impl

   template <typename Old, typename New>
   inline constexpr bool pssz_evolves_from_v =
      detail::pssz_impl::layout_evolves<Old, New>();

   template <typename Old, typename New>
   concept pssz_evolves_from = pssz_evolves_from_v<Old, New>;

   // Why a pair does not evolve, when the reason is the one that surprises:
   // the automatic offset width of the type itself moved. A record or tuple
   // without an explicit cap takes its width from the bound inferred from
   // its members (docs/pssz-spec.md 3.1), so appending an optional member
   // that is larger, or unbounded, than the room left in the width class
   // (255 / 65535 bytes) is NOT a compatible change: (int32) is written
   // with 1-byte offsets and (int32, optional<vector<uint64>>) with 4-byte
   // ones, and neither reads the other. Declare maxDynamicData on the type
   // (or on the method, for its arguments) from its first publication.
   //
   //   static_assert(psio::pssz_evolves_from<Old, New>);        // yes / no
   //   psio::require_pssz_evolves_from<Old, New>();              // says why
   template <typename Old, typename New>
   inline constexpr bool pssz_evolution_keeps_width_v =
      auto_pssz_width_v<::psio::wire_type_t<Old>> == auto_pssz_width_v<::psio::wire_type_t<New>>;

   template <typename Old, typename New>
   consteval void require_pssz_evolves_from() noexcept
   {
      static_assert(pssz_evolution_keeps_width_v<Old, New>,
                    "psio::pssz: New does not evolve from Old: the automatic offset width of "
                    "the type changes (psio::auto_pssz_width_v<Old> != "
                    "psio::auto_pssz_width_v<New>), so the two are laid out differently and "
                    "neither reads the other's bytes. A type without an explicit cap takes its "
                    "width from the bound inferred from its members; an appended optional member "
                    "must fit the room left in that width class (255 / 65535 bytes). Declare "
                    "maxDynamicData(N) on the type (on the method, for its arguments) from its "
                    "first publication, or keep the appended member bounded within the class");
      static_assert(pssz_evolves_from_v<Old, New>,
                    "psio::pssz: New does not evolve from Old (docs/pssz-spec.md 7.5 / 7.6): only "
                    "optional members may be appended; member types, order, bounds, "
                    "definitionWillNotChange and every offset width at every depth must be "
                    "unchanged (an appended or widened member below can move the width of a "
                    "list, tuple or record that holds it: declare maxDynamicData there)");
   }

   // ── "A U packs as a T" ────────────────────────────────────────────────
   //
   // `psio::packs_as<U, T>`: `psio::to_pssz(const U&)` yields the bytes of
   // a T — every value of U is written exactly as the T it stands for is
   // written, so the bytes validate, decode and view as a T. It holds for
   //
   //   - T itself, and every source of T (wire_type.hpp): a view of a T, a
   //     std::string_view for a std::string, a span for a list, a
   //     std::reference_wrapper, std::tie(...) for the tuple of values;
   //   - a reflected record whose members, in order, pack as the members of
   //     T (views, string views, spans, references standing for the owning
   //     members; nested to any depth, and through std::optional,
   //     std::vector, std::array, std::variant, tuples), with the same
   //     definitionWillNotChange, the same offset widths and the same
   //     member bounds — what the layout of T is made of. Member names do
   //     not matter: the wire has none;
   //   - a packed value, as a whole value: psio::shared_pssz<X>,
   //     psio::pssz_buffer<X> and psio::nested<X> pack as whatever X packs
   //     as (their bytes are the bytes of the X), and an X packs as them.
   //     (As a MEMBER a packed X is a byte list, and packs as a packed X
   //     only.)
   //
   // It is false for everything else: another member type, count or order,
   // an integer of another size, a record against a tuple, a type with a
   // binary adapter against anything but itself.
   //
   // The relation is symmetric and is about bytes only. It is built from
   // `psio::wire_type_t` and the layout rules of `psio::pssz_evolves_from`
   // (U and T evolve from each other).
   namespace detail::pssz_impl
   {
      // A packed value at the root of an encoding is its inner value.
      template <typename T>
      struct packed_root
      {
         using type = T;
      };
      template <typename T>
         requires(is_nested_v<T> && is_nested<T>::descends)
      struct packed_root<T> : packed_root<::psio::wire_type_t<typename is_nested<T>::inner>>
      {
      };
      template <typename T>
      using packed_root_t = typename packed_root<::psio::wire_type_t<T>>::type;

      template <typename U, typename T>
      consteval bool same_layout() noexcept
      {
         if constexpr (std::is_same_v<U, T>)
            return true;
         else
            return layout_evolves<U, T>() && layout_evolves<T, U>();
      }
      template <typename U, typename T>
      inline constexpr bool packs_as_v = same_layout<packed_root_t<U>, packed_root_t<T>>();
   }  // namespace detail::pssz_impl

   template <typename U, typename T>
   concept packs_as =
      detail::pssz_impl::packs_as_v<std::remove_cvref_t<U>, std::remove_cvref_t<T>>;

   // Explicit-width tag — `psio::pssz_<1|2|4>`. Not on the public
   // surface; retained so byte-parity regressions vs. v1's
   // `frac_format_pssz{8,16,32}` can name the exact width at the call
   // site. Production code uses `psio::pssz` which picks W via
   // `auto_pssz_width_v<T>`.
   template <std::size_t W>
   struct pssz_ : format_tag_base<pssz_<W>>
   {
      static constexpr const char*       name         = "pssz";
      static constexpr trusted_read_kind trusted_read = trusted_read_kind::refuses_non_frames;
      static constexpr sink_write_kind   sink_write   = sink_write_kind::appends;
      static constexpr std::size_t offset_width = W;
      using preferred_presentation_category = ::psio::binary_category;

      // The validated write (psio/helpers.hpp: psio::encode_checked).
      template <typename T>
      [[nodiscard]] static codec_status encode_checked(const T& value, std::vector<char>& out);

      template <typename T>
      friend void tag_invoke(decltype(::psio::encode), pssz_<W>,
                             const T& v, std::vector<char>& sink)
      {
         detail::pssz_impl::enforce_encodable(v);
         const std::size_t total = detail::pssz_impl::size_of_v<W>(v);
         detail::pssz_impl::enforce_max_dynamic<T>(total);
         const std::size_t orig = sink.size();
         sink.resize(detail::pssz_impl::checked_add(orig, total));
         ::psio::fast_buf_stream fbs(sink.data() + orig, total);
         detail::pssz_impl::encode_value<W>(v, fbs);
      }

      template <typename T>
      friend std::vector<char> tag_invoke(decltype(::psio::encode),
                                          pssz_<W>, const T& v)
      {
         detail::pssz_impl::enforce_encodable(v);
         const std::size_t total = detail::pssz_impl::size_of_v<W>(v);
         detail::pssz_impl::enforce_max_dynamic<T>(total);
         std::vector<char> out(total);
         ::psio::fast_buf_stream fbs(out.data(), total);
         detail::pssz_impl::encode_value<W>(v, fbs);
         return out;
      }

      template <typename T>
      friend T tag_invoke(decltype(::psio::decode<T>), pssz_<W>, T*,
                          std::span<const char> bytes)
      {
         return detail::pssz_impl::decode_value<W, false, T>(bytes, 0, bytes.size());
      }

      template <typename T>
      friend std::size_t tag_invoke(decltype(::psio::size_of),
                                    pssz_<W>, const T& v)
      {
         return detail::pssz_impl::size_of_v<W>(v);
      }

      // Compatible structural validation: frames carrying unknown optional
      // suffix fields are accepted (use validate_pssz_compatible to learn
      // whether any were present, validate_strict to reject them).
      template <typename T>
      friend codec_status tag_invoke(decltype(::psio::validate<T>),
                                     pssz_<W>, T*,
                                     std::span<const char> bytes) noexcept
      {
         if (auto st = detail::pssz_impl::check_max_dynamic<T>(bytes);
             !st.ok())
            return st;
         return detail::pssz_impl::validate_value<W, false, T>(bytes, 0,
                                                        bytes.size());
      }

      template <typename T>
      friend void tag_invoke(decltype(::psio::validate_or_throw<T>),
                             pssz_<W>, T*,
                             std::span<const char> bytes)
      {
         detail::pssz_impl::enforce_max_dynamic<T>(bytes.size());
         detail::pssz_impl::validate_or_throw_value<W, false, T>(
            bytes, 0, bytes.size());
      }

      template <typename T>
      friend codec_status tag_invoke(decltype(::psio::validate_strict<T>),
                                     pssz_<W>, T*,
                                     std::span<const char> bytes) noexcept
      {
         return detail::pssz_impl::validate_exact_value<W, false, T>(bytes);
      }

      template <typename T>
      friend std::unique_ptr<T> tag_invoke(decltype(::psio::make_boxed<T>),
                                           pssz_<W>, T*,
                                           std::span<const char> bytes) noexcept
      {
         return std::make_unique<T>(
            detail::pssz_impl::decode_value<W, false, T>(bytes, 0, bytes.size()));
      }
   };

   // Internal aliases — used by byte-parity tests only. Not part of
   // the public surface; do not reference from production code.
   using pssz8  = pssz_<1>;
   using pssz16 = pssz_<2>;
   using pssz32 = pssz_<4>;

   namespace detail::pssz_impl
   {
      // The bytes of `v` under the automatic profile, in a buffer of their
      // size: the one body of psio::to_pssz(v), which runs it at run time,
      // and of psio::to_pssz_constexpr(v), which runs it in a constant
      // expression.
      template <typename T>
      constexpr std::vector<char> fresh_bytes(const T& v)
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         enforce_encodable(v);
         const std::size_t total = size_of_v<W, true>(v);
         enforce_max_dynamic<T>(total);
         std::vector<char> out(total);
         ::psio::fast_buf_stream fbs(out.data(), total);
         encode_value<W, true>(v, fbs);
         return out;
      }
   }  // namespace detail::pssz_impl

   struct pssz : format_tag_base<pssz>
   {
      static constexpr const char*       name         = "pssz";
      static constexpr trusted_read_kind trusted_read = trusted_read_kind::refuses_non_frames;
      static constexpr sink_write_kind   sink_write   = sink_write_kind::appends;
      using preferred_presentation_category = ::psio::binary_category;

      // Hooks of the typed buffers (buffer.hpp): the checked encode, and
      // the checked decode that reports unknown fields.
      template <typename T>
      [[nodiscard]] static codec_status encode_checked(const T& value, std::vector<char>& out);
      template <typename T>
      [[nodiscard]] static codec_status decode_compatible(std::span<const char> bytes, T& out,
                                                          bool& has_unknown);

      template <typename T>
      friend void tag_invoke(decltype(::psio::encode), pssz,
                             const T& v, std::vector<char>& sink)
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         detail::pssz_impl::enforce_encodable(v);
         const std::size_t total = detail::pssz_impl::size_of_v<W, true>(v);
         detail::pssz_impl::enforce_max_dynamic<T>(total);
         const std::size_t orig = sink.size();
         sink.resize(detail::pssz_impl::checked_add(orig, total));
         ::psio::fast_buf_stream fbs(sink.data() + orig, total);
         detail::pssz_impl::encode_value<W, true>(v, fbs);
      }

      // Into any psio stream (stream.hpp): psio::fixed_buf_stream (a
      // caller's buffer, bounds-checked), psio::vector_stream,
      // psio::string_stream, psio::fast_buf_stream (a buffer the caller has
      // sized with pssz_size), psio::size_stream (counts only). The value
      // is checked and sized first, as for a vector, so a rejected value
      // writes nothing; offsets are relative to where the value starts, so
      // a stream that already holds bytes is appended to.
      template <typename T, ::psio::stream_sink Sink>
      friend void tag_invoke(decltype(::psio::encode), pssz, const T& v, Sink& sink)
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         detail::pssz_impl::enforce_encodable(v);
         const std::size_t total = detail::pssz_impl::size_of_v<W, true>(v);
         detail::pssz_impl::enforce_max_dynamic<T>(total);
         if constexpr (std::is_same_v<Sink, ::psio::size_stream>)
            sink.size += total;
         else
         {
            sink.about_to_write(total);
            detail::pssz_impl::encode_relative<W, true>(v, sink);
         }
      }
      // Appends to a std::string (a buffer some APIs hand out as text).
      template <typename T>
      friend void tag_invoke(decltype(::psio::encode), pssz, const T& v, std::string& sink)
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         detail::pssz_impl::enforce_encodable(v);
         const std::size_t total = detail::pssz_impl::size_of_v<W, true>(v);
         detail::pssz_impl::enforce_max_dynamic<T>(total);
         const std::size_t orig = sink.size();
         sink.resize(detail::pssz_impl::checked_add(orig, total));
         ::psio::fast_buf_stream fbs(sink.data() + orig, total);
         detail::pssz_impl::encode_value<W, true>(v, fbs);
      }

      // (Not constexpr, and it must stay so: see psio::to_pssz_constexpr.)
      template <typename T>
      friend std::vector<char> tag_invoke(decltype(::psio::encode),
                                          pssz, const T& v)
      {
         return detail::pssz_impl::fresh_bytes(v);
      }

      template <typename T>
      friend T tag_invoke(decltype(::psio::decode<T>), pssz, T*,
                          std::span<const char> bytes)
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         return detail::pssz_impl::decode_value<W, true, T>(bytes, 0, bytes.size());
      }

      template <typename T>
      friend std::size_t tag_invoke(decltype(::psio::size_of),
                                    pssz, const T& v)
      {
         return detail::pssz_impl::size_of_v<auto_pssz_width_v<T>, true>(v);
      }

      template <typename T>
      friend codec_status tag_invoke(decltype(::psio::validate<T>),
                                     pssz, T*,
                                     std::span<const char> bytes) noexcept
      {
         if (auto st = detail::pssz_impl::check_max_dynamic<T>(bytes);
             !st.ok())
            return st;
         constexpr std::size_t W = auto_pssz_width_v<T>;
         return detail::pssz_impl::validate_value<W, true, T>(bytes, 0,
                                                        bytes.size());
      }

      template <typename T>
      friend void tag_invoke(decltype(::psio::validate_or_throw<T>),
                             pssz, T*, std::span<const char> bytes)
      {
         detail::pssz_impl::enforce_max_dynamic<T>(bytes.size());
         constexpr std::size_t W = auto_pssz_width_v<T>;
         detail::pssz_impl::validate_or_throw_value<W, true, T>(
            bytes, 0, bytes.size());
      }

      template <typename T>
      friend codec_status tag_invoke(decltype(::psio::validate_strict<T>),
                                     pssz, T*,
                                     std::span<const char> bytes) noexcept
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         return detail::pssz_impl::validate_exact_value<W, true, T>(bytes);
      }

      template <typename T>
      friend std::unique_ptr<T> tag_invoke(decltype(::psio::make_boxed<T>),
                                           pssz, T*,
                                           std::span<const char> bytes) noexcept
      {
         constexpr std::size_t W = auto_pssz_width_v<T>;
         return std::make_unique<T>(
            detail::pssz_impl::decode_value<W, true, T>(bytes, 0, bytes.size()));
      }
   };

   PSIO_FORMAT_HELPERS(pssz)

   // psio::to_pssz(v) for a constant expression: the same bytes, written by
   // the same code.
   //
   // It is a second name, not `constexpr` on psio::to_pssz, because of when
   // a function template is instantiated. clang instantiates a constexpr
   // one where it is first named, and psio::to_pssz is named inside
   // records, in a member function that packs `*this`, before the
   // PSIO_REFLECT that follows the record: instantiated there, it would
   // find a type that is not reflected. psio::to_pssz is instantiated at
   // the end of the file, as every function that is not constexpr is.
   //
   // So name this one only where the types of `v` are reflected already.
   // Named earlier, under a compiler that instantiates it there, it does
   // not compile ("unsupported type"); it never writes other bytes.
   //
   // In a constant expression an object cannot be read as bytes, so each
   // scalar is written from its value (stream.hpp, detail::constant_bytes):
   // integers and enums of up to 64 bits, bool, the character types,
   // std::byte, float and double. Records, strings, lists, arrays,
   // optionals, variants and tuples of those are packed there as they are
   // at run time.
   //
   // Not all that psio::to_pssz packs is a constant. Each of these is a
   // compile error there, and never other bytes: psio::uint128 and long
   // double; a std::chrono duration; psio::bounded, psio::utf8_string and
   // psio::nested; std::map and std::set; a schema_types::Box of a type of
   // the program's own (only the Box of the schema IR is made in a
   // constant expression: schema_ir.hpp, Box). The compiler names the
   // first function on the way that is not constexpr, which is not always
   // the kind that cannot be packed: a constructor, a function of
   // psio::vector_stream, or detail::not_writable_in_a_constant_expression.
   template <typename T>
      requires detail::helpers::encodes<pssz, T>
   [[nodiscard]] constexpr std::vector<char> to_pssz_constexpr(const T& v)
   {
      return detail::pssz_impl::fresh_bytes(v);
   }

   // Decoding a type that borrows from its input (a record with
   // std::string_view / byte-span / view members: "Borrowing decode" above)
   // from a temporary buffer would leave it dangling: not allowed.
   template <typename T>
      requires detail::pssz_impl::borrows_v<T>
   T from_pssz(std::vector<char>&&) = delete;
   // Whether psio::from_pssz<T>(bytes) returns a T that points into `bytes`.
   template <typename T>
   inline constexpr bool pssz_borrows_v = detail::pssz_impl::borrows_v<T>;

   // ── Checked compatible reads ──────────────────────────────────────────
   //
   // Validate the whole known frame, accept unknown optional suffix fields
   // and report whether any were present (including inside nested records
   // and containers). A caller that intends to rewrite the value must
   // reject `has_unknown`: re-encoding the older typed value drops them.

   template <typename T, std::size_t W>
   [[nodiscard]] codec_status validate_pssz_compatible(
      pssz_<W>, std::span<const char> bytes, bool& has_unknown) noexcept
   {
      has_unknown = false;
      auto status = detail::pssz_impl::check_max_dynamic<T>(bytes);
      if (!status.ok()) return status;
      detail::pssz_impl::validate_flags flags;
      status = detail::pssz_impl::validate_value<W, false, T>(
         bytes, 0, bytes.size(), 0, &flags);
      if (status.ok()) has_unknown = flags.has_unknown;
      return status;
   }

   // Automatic profile: every logical type keeps its own width, exactly as
   // the automatic encoder and validator do.
   template <typename T>
   [[nodiscard]] codec_status validate_pssz_compatible(
      pssz, std::span<const char> bytes, bool& has_unknown) noexcept
   {
      has_unknown = false;
      auto status = detail::pssz_impl::check_max_dynamic<T>(bytes);
      if (!status.ok()) return status;
      detail::pssz_impl::validate_flags flags;
      status = detail::pssz_impl::validate_value<auto_pssz_width_v<T>, true, T>(
         bytes, 0, bytes.size(), 0, &flags);
      if (status.ok()) has_unknown = flags.has_unknown;
      return status;
   }

   namespace detail::pssz_impl
   {
      // Test support: the frame an encoder that does not check member
      // length_bounds or bitlist capacity would write. Everything else
      // (depth, UTF-8 wrappers, caps, offset widths) fails as in encode.
      // Readers must reject such frames; production code uses encode.
      template <typename Fmt, typename T>
      std::vector<char> encode_ignoring_length_bounds(Fmt, const T& value)
      {
         if (auto status = check_encode_depth_impl(value, 0, false); !status.ok())
            status_failure(status);
         constexpr bool Auto = std::is_same_v<Fmt, ::psio::pssz>;
         constexpr std::size_t W = [] {
            if constexpr (std::is_same_v<Fmt, ::psio::pssz>)
               return ::psio::auto_pssz_width<T>();
            else
               return Fmt::offset_width;
         }();
         const std::size_t total = size_of_v<W, Auto>(value);
         enforce_max_dynamic<T>(total);
         std::vector<char> out(total);
         ::psio::fast_buf_stream sink(out.data(), total);
         encode_value<W, Auto>(value, sink);
         return out;
      }
   }  // namespace detail::pssz_impl

   // ── Checked encode ────────────────────────────────────────────────────
   //
   // Appends the encoding of `value` to `out`, or returns why the value has
   // none and leaves `out` unchanged: node depth, a null Box, a utf8_string
   // that is not UTF-8 or over its bound, a member outside its length_bound,
   // a bitlist over its capacity, a value (nested ones included) that
   // violates its type's invariant — reported with the invariant's own
   // status —, a total over the type's maxDynamicData
   // cap, a nested record over its own cap, a payload that does not fit the
   // type's static offset width or the 32-bit address space, or a nonempty
   // vector of zero-size elements. It never throws and never aborts on a
   // value: usable with exceptions disabled. (Allocation failure and a
   // user-written binary adapter that throws are outside its control.)
   namespace detail::pssz_impl
   {
      template <typename T, std::size_t W>
      codec_status checked_size(pssz_<W>, const T& value, std::size_t& total)
      {
         size_check check;
         total = size_of_v<W, false>(value, &check);
         enforce_max_dynamic<T>(total, &check);
         return check.failure ? codec_fail(check.failure, 0, "pssz") : codec_ok();
      }
      template <typename T>
      codec_status checked_size(pssz, const T& value, std::size_t& total)
      {
         size_check check;
         total = size_of_v<auto_pssz_width_v<T>, true>(value, &check);
         enforce_max_dynamic<T>(total, &check);
         return check.failure ? codec_fail(check.failure, 0, "pssz") : codec_ok();
      }
   }  // namespace detail::pssz_impl

   namespace detail::pssz_impl
   {
      // The checked encoder, with the preflight it is asked for. One sizing
      // pass in checked mode; once it succeeds the write repeats exactly the
      // same arithmetic on the same value and cannot fail.
      template <typename T, typename Fmt>
      codec_status encode_checked(Fmt format, const T& value, std::vector<char>& out,
                                  encode_preflight preflight)
      {
         if (auto status = check_encode_depth_impl(value, 0, preflight); !status.ok())
            return status;
         std::size_t total = 0;
         if (auto status = checked_size(format, value, total); !status.ok())
            return status;
         if (total > std::numeric_limits<std::size_t>::max() - out.size())
            return codec_fail("pssz: encoded size overflow", 0, "pssz");
         constexpr bool        Auto = std::is_same_v<Fmt, ::psio::pssz>;
         constexpr std::size_t W    = [] {
            if constexpr (std::is_same_v<Fmt, ::psio::pssz>)
               return ::psio::auto_pssz_width<T>();
            else
               return Fmt::offset_width;
         }();
         const std::size_t orig = out.size();
         out.resize(orig + total);
         ::psio::fast_buf_stream sink(out.data() + orig, total);
         encode_value<W, Auto>(value, sink);
         return codec_ok();
      }

      // The frame of a value whose invariants (invariant.hpp) are NOT
      // checked; everything else is. For the two callers that own that
      // check themselves: a custom handler's from_text, whose `check` runs
      // next (pssz_ir_json.hpp), and tests that need the frame of a value
      // that violates an invariant — which every checking reader rejects.
      template <typename T, typename Fmt>
      [[nodiscard]] codec_status encode_ignoring_invariants(Fmt format, const T& value,
                                                            std::vector<char>& out)
      {
         return encode_checked(format, value, out, encode_preflight{true, false});
      }
   }  // namespace detail::pssz_impl

   template <typename T, typename Fmt>
   [[nodiscard]] codec_status encode_pssz_checked(Fmt format, const T& value,
                                                  std::vector<char>& out)
   {
      return detail::pssz_impl::encode_checked(format, value, out, {});
   }

   template <typename T, typename Fmt>
   [[nodiscard]] codec_status decode_pssz_checked(
      Fmt format, std::span<const char> bytes, T& out, bool& has_unknown)
   {
      auto status = validate_pssz_compatible<T>(format, bytes, has_unknown);
      if (!status.ok()) return status;
      out = ::psio::decode<T>(format, bytes);
      return codec_ok();
   }

   template <typename T>
   codec_status pssz::encode_checked(const T& value, std::vector<char>& out)
   {
      return encode_pssz_checked(pssz{}, value, out);
   }
   template <std::size_t W>
   template <typename T>
   codec_status pssz_<W>::encode_checked(const T& value, std::vector<char>& out)
   {
      return encode_pssz_checked(pssz_<W>{}, value, out);
   }
   template <typename T>
   codec_status pssz::decode_compatible(std::span<const char> bytes, T& out, bool& has_unknown)
   {
      return decode_pssz_checked(pssz{}, bytes, out, has_unknown);
   }

   // ── A method's return value ───────────────────────────────────────────
   //
   // `returns(specs)` makes the result of method I of T a bounded type, as a
   // parameter's attr does (docs/pssz-spec.md 3.5, 16): the Schema IR gives
   // the function that type as its result, and the result's bytes are that
   // type's — a `returns(max<4> | element(utf8 | max<16>))` list of strings
   // has the 1-byte offset table of BoundedList(BoundedString(16), 4), not
   // the 4-byte one of a plain std::vector<std::string>. These three are the
   // codec of a result as that type (automatic profile): what a dispatcher
   // writes and a caller reads. Without returns(...) they are the plain
   // codec of the result type.
   namespace detail::pssz_impl
   {
      // The wire type of the result: X for a method that returns a view of X.
      template <typename T, std::size_t I>
      using method_result_t =
         ::psio::wire_type_t<typename ::psio::reflect<T>::template method_result<I>>;
      template <typename T, std::size_t I>
      using method_result_ann = ann::holder_ann<::psio::detail::method_result_holder<T, I>>;
      // The offset width of the result's own table / header.
      template <typename T, std::size_t I>
      inline constexpr std::size_t method_result_width_v =
         width_for<method_result_t<T, I>, method_result_ann<T, I>>();

      // The bytes, whatever the value: for tests that need the frame of a
      // result outside its bounds.
      template <typename T, std::size_t I>
      std::vector<char> encode_method_result_unchecked(const method_result_t<T, I>& value)
      {
         using R = method_result_t<T, I>;
         using A = method_result_ann<T, I>;
         constexpr std::size_t W = method_result_width_v<T, I>;
         const std::size_t       total = size_of_v<W, true, R, A>(value, nullptr);
         std::vector<char>       out(total);
         ::psio::fast_buf_stream sink(out.data(), total);
         encode_value<W, true, R, ::psio::fast_buf_stream, A>(value, sink);
         return out;
      }

      // ── A value at an annotated position, standing alone ───────────────
      //
      // The codec of an R whose position carries A (a method's result under
      // returns(...)): the widths A selects, and the value checks `specs`
      // states — A's own tuple before normalisation, so that an order spec
      // standing alone (`returns(sorted)`, which changes no byte and leaves
      // A empty) is still checked. One implementation for the writer, the
      // validator and the checked decode, so that they accept the same set.
      // `preflight` chooses the write: validated (the default) holds the
      // value against R, A and `specs`; fast holds it against nothing that
      // is declared and fails only for a value that has no frame.

      // Whether `specs` asks for a check that only the materialised value
      // can answer (sorted / unique / unique_keys, at the position or below
      // it): the rule validate_shape applies to a record member.
      template <typename R, typename Specs>
      inline constexpr bool order_checked_at_v =
         ann::has_order_specs_deep_v<Specs> && ann::has_value_checks_v<R, Specs>;

      template <typename R, typename A, typename S, typename Specs>
      [[nodiscard]] codec_status encode_at(const S& value, std::vector<char>& out,
                                           const Specs& specs, const char* length_message,
                                           encode_preflight preflight = {})
      {
         constexpr std::size_t W = width_for<R, A>();
         if (auto status = check_encode_as<R>(value, 0, preflight); !status.ok())
            return status;
         if (preflight.bounds)
            if (auto status = ann::check_value(checkable(value), specs, length_message, "pssz");
                !status.ok())
               return status;
         size_check        check;
         const std::size_t total = size_of_as<W, true, R, A, size_check*>(value, &check);
         enforce_max_dynamic<R>(total, &check);
         if (check.failure)
            return codec_fail(check.failure, 0, "pssz");
         if (total > std::numeric_limits<std::size_t>::max() - out.size())
            return codec_fail("pssz: encoded size overflow", 0, "pssz");
         const std::size_t start = out.size();
         out.resize(start + total);
         ::psio::fast_buf_stream sink(out.data() + start, total);
         encode_as<W, true, R, ::psio::fast_buf_stream, A>(value, sink);
         return codec_ok();
      }

      // The structure, bounds, utf8 and invariants: everything the bytes
      // answer in place.
      template <typename R, typename A>
      [[nodiscard]] codec_status validate_shape_at(std::span<const char> bytes) noexcept
      {
         constexpr std::size_t W = width_for<R, A>();
         if (auto cap = check_max_dynamic<R>(bytes); !cap.ok())
            return cap;
         validate_flags flags;
         return validate_value<W, true, R, A>(bytes, 0, bytes.size(), 0, &flags);
      }
      template <typename R, typename A>
      [[nodiscard]] R decode_at(std::span<const char> bytes)
      {
         constexpr std::size_t W = width_for<R, A>();
         R                     out{};
         decode_into<W, true, R, A>(bytes, 0, bytes.size(), out);
         return out;
      }
      // Everything a checking reader refuses. The order specs compare whole
      // elements, so they are checked on the value materialised from the
      // accepted bytes, as for a record member (validate_shape).
      template <typename R, typename A, typename Specs>
      [[nodiscard]] codec_status validate_at(std::span<const char> bytes, const Specs& specs,
                                             const char* length_message) noexcept
      {
         auto status = validate_shape_at<R, A>(bytes);
         if constexpr (order_checked_at_v<R, Specs>)
            if (status.ok())
               status = ann::check_value(decode_at<R, A>(bytes), specs, length_message, "pssz");
         return status;
      }
      // validate_at, then the value: one decode whatever `specs` holds.
      template <typename R, typename A, typename Specs>
      [[nodiscard]] codec_status decode_checked_at(std::span<const char> bytes, R& out,
                                                   const Specs& specs,
                                                   const char*  length_message)
      {
         if (auto status = validate_shape_at<R, A>(bytes); !status.ok())
            return status;
         R value = decode_at<R, A>(bytes);
         if constexpr (order_checked_at_v<R, Specs>)
            if (auto status = ann::check_value(value, specs, length_message, "pssz");
                !status.ok())
               return status;
         out = std::move(value);
         return codec_ok();
      }

      inline constexpr const char* method_result_length_message =
         "psio: return value length_bound violated";
      // The compile-time checks of returns(...) (check_method_result's).
      template <typename T, std::size_t I, typename R>
      constexpr void method_result_specs_ok()
      {
         static_assert(ann::tree_ok<R, ::psio::detail::method_result_holder<T, I>>(),
                       "psio: a returns(...) annotation does not fit the method's return type");
         static_assert(::psio::detail::length_bounds_consistent(
                          ::psio::method_result_annotations<T, I>),
                       PSIO_LENGTH_BOUND_CONFLICT_MSG);
      }
   }  // namespace detail::pssz_impl

   // Appends the encoding of the result of method I of T. The two write
   // modes (docs/annotations.md 7.2):
   //
   //   encode_method_result          the FAST write: the status is that of a
   //                                 value with no frame (an offset that does
   //                                 not fit the width returns(...) selects,
   //                                 a cap, depth); the value is not held
   //                                 against what returns(...) declares
   //   encode_method_result_checked  the VALIDATED write: also refuses what
   //                                 validate_method_result refuses (outside
   //                                 returns(...), an invariant, an order)
   //
   // `value` is the result, or any source of it (wire_type.hpp): what a
   // method that returns a psio::pssz_view<X> hands back is written as an X.
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   [[nodiscard]] codec_status encode_method_result_checked(const S& value, std::vector<char>& out)
   {
      namespace pz = detail::pssz_impl;
      using R      = pz::method_result_t<T, I>;
      pz::method_result_specs_ok<T, I, R>();
      return pz::encode_at<R, pz::method_result_ann<T, I>>(
         value, out, ::psio::method_result_annotations<T, I>, pz::method_result_length_message);
   }
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   [[nodiscard]] codec_status encode_method_result(const S& value, std::vector<char>& out)
   {
      namespace pz = detail::pssz_impl;
      using R      = pz::method_result_t<T, I>;
      pz::method_result_specs_ok<T, I, R>();
      return pz::encode_at<R, pz::method_result_ann<T, I>>(
         value, out, ::psio::method_result_annotations<T, I>, pz::method_result_length_message,
         pz::encode_preflight::fast());
   }

   // ── Encoding a source AS a type ───────────────────────────────────────
   //
   // `to_pssz(source)` writes the bytes of `psio::wire_type_t<Source>`: a
   // std::tie(a, b) as the tuple of values, a std::string_view as a string,
   // a view as the value it designates (wire_type.hpp). `to_pssz_as<T>`
   // names the type instead, for a T that the source's type does not spell:
   // a method's argument tuple (which carries the method's cap and
   // parameter annotations), or any type with the same members.
   //
   //   to_pssz_as<T>(source)          a fresh buffer
   //
   // The two write modes (docs/annotations.md 7.2): `to_pssz_as` is the FAST
   // write, as `to_pssz` — the source is not held against what T declares —
   // and `to_pssz_as_checked` the VALIDATED one, as `to_pssz_checked`.
   //   to_pssz_as<T>(source, out)     appends
   //   pssz_size_as<T>(source)
   //   method_args_to_pssz<T, I>(args...)   the argument tuple of method I
   //   method_args_append_pssz<T, I>(out, args...)
   //                                  of T from the arguments themselves,
   //                                  none of them copied: each may be the
   //                                  parameter's type, a source of it (a
   //                                  view, a std::string_view, ...) or a
   //                                  value that converts to it
   //
   // The source must be a source of exactly T: `wire_type_t<Source>` is T,
   // or T's tuple for an annotated tuple. Anything else is a compile error
   // (the bytes of a std::uint32_t are not those of a std::uint64_t).
   namespace detail::pssz_impl
   {
      // A source of T for to_pssz_as<T>: something that packs as T, or —
      // for an annotated tuple, whose cap and element annotations the
      // source cannot spell — as the tuple of its elements.
      template <typename T, typename S>
      inline constexpr bool source_of_v = packs_as_v<S, T>;
      template <typename Meta, typename... Ts, typename S>
      inline constexpr bool source_of_v<::psio::annotated_tuple<Meta, Ts...>, S> =
         packs_as_v<S, std::tuple<Ts...>> ||
         std::is_same_v<::psio::wire_type_t<S>, ::psio::annotated_tuple<Meta, Ts...>>;

      // An argument of a call through its packed form, for parameter wire
      // type P. It is taken exactly as an ordinary C++ call of the method
      // would take it:
      //   - an argument that already is a source of P (a P, a view of one,
      //     a std::string_view for a std::string, ...) is written as it
      //     stands, by reference: nothing is copied or converted;
      //   - anything else is converted to P IMPLICITLY — copy-initialization,
      //     `P p = std::forward<Arg>(arg);` — so explicit constructors and
      //     explicit conversion operators are not considered, and a
      //     conversion operator that is not const, or is &&-qualified, is
      //     usable because the argument is forwarded as it was given.
      template <typename P, typename Arg>
      inline constexpr bool arg_is_source_v = packs_as_v<std::remove_cvref_t<Arg>, P>;
      template <typename P, typename Arg>
      using arg_source_t = std::conditional_t<arg_is_source_v<P, Arg>,
                                              const std::remove_cvref_t<Arg>&, P>;
      template <typename P, typename Arg>
      concept method_argument_for =
         arg_is_source_v<P, Arg> || std::is_convertible_v<Arg, P>;
      template <typename P, typename Arg>
      constexpr arg_source_t<P, Arg> arg_source(Arg&& arg)
      {
         if constexpr (arg_is_source_v<P, Arg>)
            return arg;
         else
            // The return statement copy-initializes the P.
            return std::forward<Arg>(arg);
      }
      template <typename Tuple, typename... Args>
      inline constexpr bool method_arguments_for_v = false;
      template <typename Tuple, typename... Args>
         requires(std::tuple_size_v<Tuple> == sizeof...(Args))
      inline constexpr bool method_arguments_for_v<Tuple, Args...> =
         []<std::size_t... Ns>(std::index_sequence<Ns...>) {
            return (method_argument_for<std::tuple_element_t<Ns, Tuple>, Args> && ... && true);
         }(std::index_sequence_for<Args...>{});
   }  // namespace detail::pssz_impl

   // `to_pssz_as<T>(source)` writes a T: the source packs as T
   // (`psio::packs_as`), or T is an annotated tuple (a method's argument
   // tuple) and the source packs as the tuple of its elements.
   template <typename S, typename T>
   concept pssz_source_of =
      detail::pssz_impl::source_of_v<std::remove_cvref_t<T>, std::remove_cvref_t<S>>;

   namespace detail::pssz_impl
   {
      // The type the walk lays `S` out as when it is written as T: T
      // itself when the source spells it (or cannot: an annotated tuple),
      // else the source's own wire type, whose bytes are T's (packs_as).
      template <typename T, typename S>
      using encode_as_t = std::conditional_t<
         std::is_same_v<::psio::wire_type_t<S>, T> || requires { typename T::psio_annotated_tuple; },
         T, ::psio::wire_type_t<S>>;
   }  // namespace detail::pssz_impl

   namespace detail::pssz_impl
   {
      template <typename T, typename S>
      void append_as(const S& source, std::vector<char>& out, encode_preflight preflight)
      {
         using E                 = encode_as_t<T, S>;
         constexpr std::size_t W = auto_pssz_width_v<E>;
         if (auto status = check_encode_as<E>(source, 0, preflight); !status.ok())
            status_failure(status);
         const std::size_t total = size_of_as<W, true, E, no_ann, std::nullptr_t>(source, nullptr);
         const std::size_t orig  = out.size();
         out.resize(checked_add(orig, total));
         ::psio::fast_buf_stream sink(out.data() + orig, total);
         encode_as<W, true, E, ::psio::fast_buf_stream, no_ann>(source, sink);
      }
   }  // namespace detail::pssz_impl

   template <typename T, typename S>
      requires pssz_source_of<S, T>
   void to_pssz_as(const S& source, std::vector<char>& out)
   {
      detail::pssz_impl::append_as<T>(source, out, detail::pssz_impl::encode_preflight::fast());
   }
   template <typename T, typename S>
      requires pssz_source_of<S, T>
   [[nodiscard]] std::vector<char> to_pssz_as(const S& source)
   {
      std::vector<char> out;
      to_pssz_as<T>(source, out);
      return out;
   }
   template <typename T, typename S>
      requires pssz_source_of<S, T>
   void to_pssz_as_checked(const S& source, std::vector<char>& out)
   {
      detail::pssz_impl::append_as<T>(source, out,
                                      detail::pssz_impl::encode_preflight::validated());
   }
   template <typename T, typename S>
      requires pssz_source_of<S, T>
   [[nodiscard]] std::vector<char> to_pssz_as_checked(const S& source)
   {
      std::vector<char> out;
      to_pssz_as_checked<T>(source, out);
      return out;
   }
   template <typename T, typename S>
      requires pssz_source_of<S, T>
   [[nodiscard]] std::size_t pssz_size_as(const S& source)
   {
      namespace pz = detail::pssz_impl;
      using E      = pz::encode_as_t<T, S>;
      return pz::size_of_as<auto_pssz_width_v<E>, true, E, pz::no_ann, std::nullptr_t>(source,
                                                                                    nullptr);
   }

   // ── Packing in place ──────────────────────────────────────────────────
   //
   // A member that is "the packed bytes of a value" — a psio::nested<X>, a
   // psio::shared_pssz<X>, or a plain byte list (std::vector<char>) that
   // holds an encoding, as the arguments inside an action do — can be
   // written from bytes that already exist, or from the VALUE: the encoder
   // sizes a value before it writes the first byte, so the inner value is
   // written straight into the buffer of the enclosing one. No inner buffer
   // is made, however deep the layers go.
   //
   //   nested_of(value)             a source of psio::nested<X>: the member
   //   nested_as<X>(source)         is validated as an X by readers
   //   packed(value)                a source of std::vector<char>: a byte
   //   packed_as<X>(source)         list whose content is to_pssz(value)
   //   method_args_nested<T, I>(args...)   the same for the argument tuple
   //   method_args_packed<T, I>(args...)   of method I of T, from the
   //                                       arguments as a call takes them
   //                                       (method_args_to_pssz)
   //
   // They are sources (wire_type.hpp), like a std::string_view for a
   // std::string: a record that declares such a member packs as
   // (psio::packs_as) the record with the owning member, is accepted as a
   // method argument for it, and writes exactly the bytes of the two-step
   // form — to_pssz(Outer{nested<X>::from(x)}) == to_pssz(OuterRef{nested_of(x)}).
   // `X` is the wire type of the value (psio::wire_type_t), or the type
   // named with `_as` (a method's argument tuple, which a source cannot
   // spell).
   //
   // An lvalue is referred to, not copied, and must outlive the encode; an
   // rvalue is moved into the source, so the layers can be built in one
   // expression and returned from a function:
   //
   //   psio::to_pssz(CallRef{id, psio::nested_of(ActionRef{sender, psio::packed(args)})});
   //
   // The value is checked where it is encoded — its bounds, invariants and
   // caps, as psio::nested<X>::from(value) checks them — so a value with no
   // encoding fails the enclosing encode, before anything is written.
   namespace detail::pssz_impl
   {
      // What an in-place source holds: a reference to an lvalue, the value
      // of an rvalue.
      template <typename V>
      using in_place_held_t =
         std::conditional_t<std::is_lvalue_reference_v<V>, const std::remove_cvref_t<V>&,
                            std::remove_cvref_t<V>>;

      template <typename X, typename Held>
      class in_place
      {
         Held held_;

       public:
         using source_type = std::remove_cvref_t<Held>;
         static_assert(source_of_v<X, source_type>,
                       "psio: the value is not a source of the type it is packed as "
                       "(psio::pssz_source_of<Source, X>)");
         // The type the walk lays the source out as (to_pssz_as).
         using psio_in_place_type = encode_as_t<X, source_type>;
         using value_type         = X;

         template <typename V>
            requires std::constructible_from<Held, V&&>
         constexpr explicit in_place(V&& value) : held_(std::forward<V>(value))
         {
         }
         [[nodiscard]] constexpr const source_type& source() const noexcept { return held_; }
         // The number of bytes it writes: the size of the encoding.
         [[nodiscard]] std::size_t size() const { return pssz_size_as<X>(held_); }
      };
   }  // namespace detail::pssz_impl

   // A source of psio::nested<X>: the value, written in place.
   template <typename X, typename Held = const X&>
   class nested_ref : public detail::pssz_impl::in_place<X, Held>
   {
    public:
      static constexpr bool psio_in_place_descends = true;
      using detail::pssz_impl::in_place<X, Held>::in_place;
   };
   // A source of a byte list (std::vector<char>) that holds the encoding of
   // an X: the value, written in place.
   template <typename X, typename Held = const X&>
   class packed_ref : public detail::pssz_impl::in_place<X, Held>
   {
    public:
      static constexpr bool psio_in_place_descends = false;
      using detail::pssz_impl::in_place<X, Held>::in_place;
   };
   template <typename X, typename Held>
   struct wire_type<nested_ref<X, Held>>
   {
      using type = nested<X>;
   };
   template <typename X, typename Held>
   struct wire_type<packed_ref<X, Held>>
   {
      using type = std::vector<char>;
   };

   template <typename V>
   [[nodiscard]] constexpr auto nested_of(V&& value)
   {
      return nested_ref<wire_type_t<V>, detail::pssz_impl::in_place_held_t<V>>{
         std::forward<V>(value)};
   }
   template <typename X, typename V>
      requires pssz_source_of<V, X>
   [[nodiscard]] constexpr auto nested_as(V&& value)
   {
      return nested_ref<X, detail::pssz_impl::in_place_held_t<V>>{std::forward<V>(value)};
   }
   template <typename V>
   [[nodiscard]] constexpr auto packed(V&& value)
   {
      return packed_ref<wire_type_t<V>, detail::pssz_impl::in_place_held_t<V>>{
         std::forward<V>(value)};
   }
   template <typename X, typename V>
      requires pssz_source_of<V, X>
   [[nodiscard]] constexpr auto packed_as(V&& value)
   {
      return packed_ref<X, detail::pssz_impl::in_place_held_t<V>>{std::forward<V>(value)};
   }

   // Whether `args...` can be passed to method I of T: as many as the
   // method takes, each a source of its parameter or implicitly convertible
   // to it — what an ordinary call `obj.method(args...)` accepts.
   template <typename T, std::size_t I, typename... Args>
   concept method_arguments =
      detail::pssz_impl::method_arguments_for_v<
         typename reflect<T>::template method_arg_tuple<I>, Args...>;

   namespace detail::pssz_impl
   {
   template <typename T, std::size_t I, typename... Args>
   void method_args_append(std::vector<char>& out, encode_preflight preflight, Args&&... args)
   {
      using Tuple = typename reflect<T>::template method_arg_tuple<I>;
      static_assert(sizeof...(Args) >= std::tuple_size_v<Tuple>,
                    "psio::method_args_to_pssz: too few arguments passed to the method");
      static_assert(sizeof...(Args) <= std::tuple_size_v<Tuple>,
                    "psio::method_args_to_pssz: too many arguments passed to the method");
      [&]<std::size_t... Ns>(std::index_sequence<Ns...>) {
         static_assert(
            (detail::pssz_impl::method_argument_for<std::tuple_element_t<Ns, Tuple>, Args> &&
             ... && true),
            "psio::method_args_to_pssz: an argument is neither a source of its parameter's "
            "type (psio::wire_type_t<Argument> is the parameter's wire type) nor implicitly "
            "convertible to it; as in an ordinary call, explicit constructors and explicit "
            "conversion operators are not used: convert the argument at the call");
         // (Each element is the argument itself, by reference, or the
         // parameter converted from it in place: no copy of either.)
         const std::tuple<
            detail::pssz_impl::arg_source_t<std::tuple_element_t<Ns, Tuple>, Args>...>
            sources{detail::pssz_impl::arg_source<std::tuple_element_t<Ns, Tuple>, Args>(
               std::forward<Args>(args))...};
         append_as<Tuple>(sources, out, preflight);
      }(std::index_sequence_for<Args...>{});
   }
   }  // namespace detail::pssz_impl

   // The arguments of a call to method I of T, as the callee reads them.
   // The two write modes (docs/annotations.md 7.2): `method_args_to_pssz` /
   // `method_args_append_pssz` are the FAST write — the arguments are the
   // caller's own values and are not held against what the parameters
   // declare; the callee validates what it is sent — and the `_checked`
   // forms the VALIDATED write, which refuses what validate_method_args
   // would refuse.
   template <typename T, std::size_t I, typename... Args>
   void method_args_append_pssz(std::vector<char>& out, Args&&... args)
   {
      detail::pssz_impl::method_args_append<T, I>(out, detail::pssz_impl::encode_preflight::fast(),
                                                  std::forward<Args>(args)...);
   }
   template <typename T, std::size_t I, typename... Args>
   [[nodiscard]] std::vector<char> method_args_to_pssz(Args&&... args)
   {
      std::vector<char> out;
      method_args_append_pssz<T, I>(out, std::forward<Args>(args)...);
      return out;
   }
   template <typename T, std::size_t I, typename... Args>
   void method_args_append_pssz_checked(std::vector<char>& out, Args&&... args)
   {
      detail::pssz_impl::method_args_append<T, I>(
         out, detail::pssz_impl::encode_preflight::validated(), std::forward<Args>(args)...);
   }
   template <typename T, std::size_t I, typename... Args>
   [[nodiscard]] std::vector<char> method_args_to_pssz_checked(Args&&... args)
   {
      std::vector<char> out;
      method_args_append_pssz_checked<T, I>(out, std::forward<Args>(args)...);
      return out;
   }

   // The arguments of a call as a member written in place ("Packing in
   // place" above): what method_args_to_pssz<T, I>(args...) returns as
   // bytes, as a source of those bytes — of a std::vector<char>
   // (method_args_packed) or of a psio::nested<method_arg_tuple<I>>
   // (method_args_nested). Arguments are taken as method_args_to_pssz takes
   // them; an lvalue that is written as it stands is referred to, anything
   // else (an rvalue, a converted argument) is held.
   namespace detail::pssz_impl
   {
      template <typename P, typename Arg>
      using arg_held_t =
         std::conditional_t<arg_is_source_v<P, Arg>, in_place_held_t<Arg>, P>;
      // The element: the argument itself (referred to, or moved in), or
      // the parameter copy-initialized from it — never an explicit
      // conversion (arg_source).
      template <typename P, typename Arg>
      constexpr arg_held_t<P, Arg> arg_held(Arg&& arg)
      {
         if constexpr (arg_is_source_v<P, Arg> && std::is_lvalue_reference_v<Arg>)
            return arg;
         else
            return std::forward<Arg>(arg);
      }
      template <typename T, std::size_t I, typename... Args>
      struct method_args_held
      {
         using Tuple = typename reflect<T>::template method_arg_tuple<I>;
         static_assert(sizeof...(Args) >= std::tuple_size_v<Tuple>,
                       "psio::method_args_packed: too few arguments passed to the method");
         static_assert(sizeof...(Args) <= std::tuple_size_v<Tuple>,
                       "psio::method_args_packed: too many arguments passed to the method");
         template <typename Seq>
         struct with;
         template <std::size_t... Ns>
         struct with<std::index_sequence<Ns...>>
         {
            static_assert(
               (method_argument_for<std::tuple_element_t<Ns, Tuple>, Args> && ... && true),
               "psio::method_args_packed: an argument is neither a source of its parameter's "
               "type nor implicitly convertible to it (see psio::method_args_to_pssz)");
            using type = std::tuple<arg_held_t<std::tuple_element_t<Ns, Tuple>, Args>...>;
         };
         using type = typename with<std::index_sequence_for<Args...>>::type;
      };
   }  // namespace detail::pssz_impl

   template <typename T, std::size_t I, typename... Args>
   [[nodiscard]] constexpr auto method_args_packed(Args&&... args)
   {
      using Tuple = typename reflect<T>::template method_arg_tuple<I>;
      using Held  = typename detail::pssz_impl::method_args_held<T, I, Args...>::type;
      return [&]<std::size_t... Ns>(std::index_sequence<Ns...>) {
         return packed_ref<Tuple, Held>{
            Held{detail::pssz_impl::arg_held<std::tuple_element_t<Ns, Tuple>, Args>(
               std::forward<Args>(args))...}};
      }(std::index_sequence_for<Args...>{});
   }
   template <typename T, std::size_t I, typename... Args>
   [[nodiscard]] constexpr auto method_args_nested(Args&&... args)
   {
      using Tuple = typename reflect<T>::template method_arg_tuple<I>;
      using Held  = typename detail::pssz_impl::method_args_held<T, I, Args...>::type;
      return [&]<std::size_t... Ns>(std::index_sequence<Ns...>) {
         return nested_ref<Tuple, Held>{
            Held{detail::pssz_impl::arg_held<std::tuple_element_t<Ns, Tuple>, Args>(
               std::forward<Args>(args))...}};
      }(std::index_sequence_for<Args...>{});
   }

   // The type the result of method I of T is encoded as: X for a method
   // that returns a psio::pssz_view<X> (wire_type.hpp); void for a method
   // that returns nothing.
   template <typename T, std::size_t I>
   using method_result_t = detail::pssz_impl::method_result_t<T, I>;

   // Checks `bytes` as the result of method I of T: everything
   // decode_method_result / method_result_from_pssz refuse, the
   // `sorted` / `unique` / `unique_keys` of returns(...) included — bytes
   // this accepts may be read through a view, or decoded as trusted. A
   // method that returns nothing has no result bytes: only the empty span
   // is its result.
   template <typename T, std::size_t I>
   [[nodiscard]] codec_status validate_method_result(std::span<const char> bytes) noexcept
   {
      namespace pz = detail::pssz_impl;
      using R      = pz::method_result_t<T, I>;
      if constexpr (std::is_void_v<R>)
         return bytes.empty() ? codec_ok()
                              : codec_fail("pssz: a method with no result returned bytes", 0,
                                           "pssz");
      else
      {
         pz::method_result_specs_ok<T, I, R>();
         return pz::validate_at<R, pz::method_result_ann<T, I>>(
            bytes, ::psio::method_result_annotations<T, I>, pz::method_result_length_message);
      }
   }

   // Validates and decodes the result of method I of T. It accepts exactly
   // what validate_method_result accepts; `out` is unchanged otherwise.
   template <typename T, std::size_t I>
   [[nodiscard]] codec_status decode_method_result(std::span<const char> bytes,
                                                   detail::pssz_impl::method_result_t<T, I>& out)
   {
      namespace pz = detail::pssz_impl;
      using R      = pz::method_result_t<T, I>;
      pz::method_result_specs_ok<T, I, R>();
      return pz::decode_checked_at<R, pz::method_result_ann<T, I>>(
         bytes, out, ::psio::method_result_annotations<T, I>, pz::method_result_length_message);
   }

   // ── A result in one call ──────────────────────────────────────────────
   //
   // The mirror of method_args_to_pssz / invoke_method_pssz for the value
   // that travels back. Every one of them writes or reads the result AS
   // returns(...) TYPES IT — its caps, `utf8` and element rules applied, and
   // the offset widths of the bounded type — which the plain codec of the
   // return type (psio::to_pssz / from_pssz<R>) does not.
   //
   //   method_result_to_pssz<T, I>(value)            the callee: a fresh buffer
   //   method_result_append_pssz<T, I>(out, value)   ... appended
   //   method_result_from_pssz<T, I>(bytes)          the caller: validate, decode
   //   method_result_from_pssz<T, I>(trusted{bytes}) decode without validating
   //   validate_method_result<T, I>(bytes)           codec_status
   //   validated_method_result_view<T, I>(bytes)     validate, then view
   //                                                 (pssz_view.hpp)
   //
   // The first four fail through psio::codec_abort (a codec_exception where
   // exceptions are enabled); encode_method_result / decode_method_result
   // are the same operations returning a codec_status.
   //
   // An EMPTY OPTIONAL RESULT IS ZERO BYTES when its payload cannot be
   // (docs/pssz-spec.md 5.5.1: a number, a record, a variant, ...): "the
   // callee returned no bytes" and "the callee returned None" are then the
   // same frame, the empty span validates and decodes as std::nullopt, and
   // a present value is its own encoding with nothing added. An optional
   // whose payload can itself be empty (a string, a list: 5.5.2) carries a
   // selector byte instead — None is `00`, a present value `01` and its
   // encoding — and the empty span is not a result of such a method. A
   // method that returns nothing has no result bytes;
   // method_result_from_pssz of it accepts only the empty span.
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   void method_result_append_pssz(std::vector<char>& out, const S& value)
   {
      if (auto status = encode_method_result<T, I>(value, out); !status.ok())
         ::psio::codec_abort(status.error());
   }
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   [[nodiscard]] std::vector<char> method_result_to_pssz(const S& value)
   {
      std::vector<char> out;
      method_result_append_pssz<T, I>(out, value);
      return out;
   }
   // The validated write of a result (the fast one is above): refuses what
   // validate_method_result refuses.
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   void method_result_append_pssz_checked(std::vector<char>& out, const S& value)
   {
      if (auto status = encode_method_result_checked<T, I>(value, out); !status.ok())
         ::psio::codec_abort(status.error());
   }
   template <typename T, std::size_t I, typename S>
      requires std::same_as<::psio::wire_type_t<S>, detail::pssz_impl::method_result_t<T, I>>
   [[nodiscard]] std::vector<char> method_result_to_pssz_checked(const S& value)
   {
      std::vector<char> out;
      method_result_append_pssz_checked<T, I>(out, value);
      return out;
   }

   template <typename T, std::size_t I>
   [[nodiscard]] method_result_t<T, I> method_result_from_pssz(trusted bytes)
   {
      namespace pz = detail::pssz_impl;
      using R      = pz::method_result_t<T, I>;
      if constexpr (!std::is_void_v<R>)
      {
         return pz::decode_at<R, pz::method_result_ann<T, I>>(bytes.bytes);
      }
   }
   template <typename T, std::size_t I>
   [[nodiscard]] method_result_t<T, I> method_result_from_pssz(std::span<const char> bytes)
   {
      using R = detail::pssz_impl::method_result_t<T, I>;
      if constexpr (std::is_void_v<R>)
      {
         if (auto status = validate_method_result<T, I>(bytes); !status.ok())
            ::psio::codec_abort(status.error());
      }
      else
      {
         R out{};
         if (auto status = decode_method_result<T, I>(bytes, out); !status.ok())
            ::psio::codec_abort(status.error());
         return out;
      }
   }

   // ── Nested values (psio::nested<T>, psio::pssz_buffer<T>, shared_pssz<T>) ──
   //
   // The walks declared in detail/nested_fwd.hpp. N is any type for which
   // detail::is_nested holds: its bytes are the automatic-profile encoding
   // of is_nested<N>::inner.
   namespace detail::nested_impl
   {
      // Depth counting matches the validator: the member is a node at
      // `depth` and the inner value's root is the node below it. The inner
      // bytes are not walked (a nested value holds a valid encoding), so
      // only the boundary is checked here; a reader counts the levels of
      // the inner value as well.
      template <typename N>
      codec_status pssz_check_encode(const N& value, std::size_t depth)
      {
         if constexpr (is_nested<N>::descends)
         {
            if (depth + 1 > kMaxValidationDepth)
               return codec_fail("pssz: max depth exceeded", 0, "pssz");
         }
         else if (value.size() != 0 && depth + 1 > kMaxValidationDepth)
            return codec_fail("pssz: max depth exceeded", 0, "pssz");
         return codec_ok();
      }

      template <typename N, typename Flags>
      codec_status pssz_validate(std::span<const char> bytes, std::size_t depth,
                                 Flags* flags) noexcept
      {
         namespace pi = ::psio::detail::pssz_impl;
         if constexpr (!is_nested<N>::descends)
         {
            // Opaque: a list of bytes.
            if (!bytes.empty() && depth + 1 > kMaxValidationDepth)
               return codec_fail("pssz: max depth exceeded", 0, "pssz");
            return codec_ok();
         }
         else
         {
            using T               = typename is_nested<N>::inner;
            constexpr std::size_t W = ::psio::auto_pssz_width<T>();
            // Exact-schema mode: the bytes must be the one canonical
            // encoding of a T, with no unknown fields.
            if (flags && flags->exact)
               return pi::validate_exact_value<W, true, T>(bytes, depth + 1);
            return pi::validate_value<W, true, T>(bytes, 0, bytes.size(), depth + 1, flags);
         }
      }
   }  // namespace detail::nested_impl

}  // namespace psio

#include <psio/detail/pssz_assoc.hpp>
