// Tests for psio/schema_constexpr.hpp — a schema as a compile-time constant.
//
// The constant must be, byte for byte, what the run-time writer packs for
// the same declarations: psio::to_pssz of the Schema that
// psio::SchemaBuilder builds. The run-time side of every comparison below
// is written out here with those two calls, not taken from the header
// under test.

#include <psio/schema_constexpr.hpp>

#include <psio/pssz.hpp>
#include <psio/schema_builder.hpp>

#include <catch.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <variant>
#include <vector>

// ─── An interface with a handful of types ────────────────────────────
//
// Structs holding structs, a vector, an optional, a variant, every integer
// width, a byte list, a member with a default.

namespace test_scx
{
   struct Widths
   {
      std::uint8_t  a    = 0;
      std::int8_t   b    = 0;
      std::uint16_t c    = 0;
      std::int16_t  d    = 0;
      std::uint32_t e    = 0;
      std::int32_t  f    = 0;
      std::uint64_t g    = 0;
      std::int64_t  h    = 0;
      bool          flag = false;
   };
   PSIO_REFLECT(Widths, a, b, c, d, e, f, g, h, flag)

   struct Inner
   {
      std::string   label;
      std::uint32_t weight = 7;
   };
   PSIO_REFLECT(Inner, label, weight)

   struct Outer
   {
      Inner                                           first;
      std::vector<Inner>                              many;
      std::optional<Widths>                           widths;
      std::variant<std::uint32_t, std::string, Inner> choice;
      std::vector<std::uint8_t>                       bytes;
   };
   PSIO_REFLECT(Outer, first, many, widths, choice, bytes)

   // Shapes beyond the handful: an enum, floats, a duration, an array,
   // defaults that are not zero; and a map and a set.
   enum class Color : std::uint8_t
   {
      red,
      green
   };
   struct Wide
   {
      float                        x = 0;
      double                       y = 0;
      std::chrono::seconds         age{};
      std::array<std::uint16_t, 3> triple{};
      Color                        color{};
      std::int16_t                 below = -3;
      bool                         on    = true;
   };
   PSIO_REFLECT(Wide, x, y, age, triple, color, below, on)

   // (No scalar beside the map and the set: the builder reads a scalar
   // member's initialiser from a default-constructed record, and a record
   // holding a std::map is not one a constant expression can construct.)
   struct Keyed
   {
      std::map<std::string, std::uint32_t> by_name;
      std::set<std::uint16_t>              ids;
   };
   PSIO_REFLECT(Keyed, by_name, ids)
}  // namespace test_scx

using test_scx::Inner;
using test_scx::Keyed;
using test_scx::Outer;
using test_scx::Wide;
using test_scx::Widths;

struct scx_api
{
   static Outer         get(std::uint64_t id);
   static void          put(Outer value, std::optional<std::string> memo);
   static std::uint32_t count();
};

struct scx_wide_api
{
   static Wide  read(std::uint32_t at);
   static Keyed keyed();
};

PSIO_PACKAGE(scx_pkg, "1.0.0");
#undef PSIO_CURRENT_PACKAGE_
#define PSIO_CURRENT_PACKAGE_ PSIO_PACKAGE_TYPE_(scx_pkg)

PSIO_INTERFACE(scx_api,
               types(Outer, Inner, Widths),
               funcs(func(get, id), func(put, value, memo), func(count)))

PSIO_INTERFACE(scx_wide_api, types(Wide, Keyed), funcs(func(read, at), func(keyed)))

namespace
{
   // Today's run-time writer for interface Tag.
   template <typename Tag>
   std::vector<char> runtime_bytes()
   {
      return psio::to_pssz(psio::SchemaBuilder{}.insert_interface<Tag>().build());
   }

   template <std::size_t N>
   std::vector<char> as_vector(const std::array<char, N>& bytes)
   {
      return {bytes.begin(), bytes.end()};
   }
}  // namespace

// ─── The constant is the run-time writer's bytes ─────────────────────

TEST_CASE("schema constant: the bytes the run-time writer packs", "[schema_constexpr]")
{
   static constexpr auto& constant = psio::interface_schema_constant<scx_api>;
   const std::vector<char> runtime = runtime_bytes<scx_api>();

   REQUIRE(runtime.size() > 1000);  // a schema of some size, not an empty one
   CHECK(as_vector(constant) == runtime);
}

TEST_CASE("schema constant: floats, time, arrays, enums, defaults, maps", "[schema_constexpr]")
{
   static constexpr auto& constant = psio::interface_schema_constant<scx_wide_api>;

   CHECK(as_vector(constant) == runtime_bytes<scx_wide_api>());
}

// ─── The constant is a schema ────────────────────────────────────────

TEST_CASE("schema constant: reads back as the schema the builder builds", "[schema_constexpr]")
{
   static constexpr auto& constant = psio::interface_schema_constant<scx_api>;
   const std::span<const char> bytes{constant.data(), constant.size()};

   REQUIRE(psio::validate_pssz<psio::Schema>(bytes).ok());
   const auto schema = psio::from_pssz<psio::Schema>(bytes);
   CHECK(schema == psio::SchemaBuilder{}.insert_interface<scx_api>().build());

   REQUIRE(schema.interfaces.size() == 1);
   CHECK(schema.interfaces[0].name == "scx_api");
   CHECK(schema.interfaces[0].funcs.size() == 3);
   CHECK(schema.get("Outer") != nullptr);
   CHECK(schema.get("Inner") != nullptr);
   CHECK(schema.get("Widths") != nullptr);
}

// ─── The constant is what the two compile-time calls make ────────────
//
// constant_bytes cuts the array from a buffer of fixed capacity: these
// hold that the cut loses nothing and adds nothing. Both sides are made by
// the compiler, so they say nothing of the run-time writer; the cases
// above run it.

static_assert(std::ranges::equal(
   psio::interface_schema_constant<scx_api>,
   psio::to_pssz_constexpr(
      psio::ConstexprSchemaBuilder{}.insert_interface<scx_api>().build())));
static_assert(std::ranges::equal(
   psio::interface_schema_constant<scx_wide_api>,
   psio::to_pssz_constexpr(
      psio::ConstexprSchemaBuilder{}.insert_interface<scx_wide_api>().build())));

// ─── Any bytes a constant expression makes ───────────────────────────

namespace
{
   struct three_bytes
   {
      static constexpr std::vector<char> make() { return {'\x01', '\x00', '\x7f'}; }
   };
   struct no_bytes
   {
      static constexpr std::vector<char> make() { return {}; }
   };
}  // namespace

TEST_CASE("constant_bytes: exactly the bytes made, of exactly their size", "[schema_constexpr]")
{
   STATIC_REQUIRE(psio::constant_bytes<three_bytes>.size() == 3);
   CHECK(as_vector(psio::constant_bytes<three_bytes>) == std::vector<char>{'\x01', '\x00', '\x7f'});
   STATIC_REQUIRE(psio::constant_bytes<no_bytes>.size() == 0);
}
