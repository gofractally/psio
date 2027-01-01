// A record's own function that builds the record's schema.
//
// PSIO_REFLECT follows a record, so a function written inside the record
// names psio::SchemaBuilder before the record is reflected. What it builds
// must be the schema of the reflected record all the same: the bytes below
// are what the builder gave for these declarations before it could run in
// a constant expression, written out in full.
//
// A compiler may instantiate a function template where it is first named
// instead of at the end of the file. For the builder's run-time calls that
// is too early: the record is not reflected there, and it would be written
// as a type the builder knows nothing of ("unknown"), without an error.

#include <psio/pssz.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_builder.hpp>

#include <catch.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace
{
   std::string hex(const std::vector<char>& bytes)
   {
      static constexpr char digits[] = "0123456789abcdef";
      std::string           out;
      for (const char c : bytes)
      {
         const auto byte = static_cast<unsigned char>(c);
         out.push_back(digits[byte >> 4]);
         out.push_back(digits[byte & 15]);
      }
      return out;
   }

   std::vector<std::string> type_names(const psio::Schema& schema)
   {
      std::vector<std::string> out;
      for (const auto& type : schema.types)
         out.push_back(type.name);
      return out;
   }

   // psio::to_pssz of the schema of
   //    struct Msg { std::uint32_t a = 7; std::uint16_t b = 9; };
   // inserted as "message": 343 bytes.
   const std::string message_schema =
      "1800000018000000280000002800000028000000280000004f0100000c0000000c000000"
      "0c0000000c00000010000000ba000000db000000fc0000000c0000000c0000000f000000"
      "a60000004d736704000000040000000108000000080000008a0000000800000045000000"
      "0c0000000c0000000d000000200000006104000000040000000d04000000040000004031"
      "0400000008000000080000000f00000064656661756c7401370c0000000c0000000d0000"
      "00200000006204000000040000000d040000000400000040320400000008000000080000"
      "000f00000064656661756c7401390c0000000c0000000e0000001d000000403104000000"
      "04000000080520000000000c0000000c0000000e0000001d000000403204000000040000"
      "00080510000000000c0000000c00000013000000270000006d6573736167650400000004"
      "0000000d04000000040000004d736701000000";

   const std::vector<std::string> message_types = {"Msg", "@1", "@2", "message"};
}  // namespace

// ─── The function is called ──────────────────────────────────────────

namespace test_own_function
{
   struct Msg
   {
      std::uint32_t a = 7;
      std::uint16_t b = 9;

      static psio::Schema schema() { return psio::SchemaBuilder{}.insert<Msg>("message").build(); }
   };
   PSIO_REFLECT(Msg, a, b)
}  // namespace test_own_function

TEST_CASE("before reflect: a record's own function builds its schema", "[schema_builder]")
{
   const psio::Schema schema = test_own_function::Msg::schema();

   CHECK(type_names(schema) == message_types);
   REQUIRE(message_schema.size() == 2 * 343);
   CHECK(hex(psio::to_pssz(schema)) == message_schema);
}

// ─── The function is only there ──────────────────────────────────────
//
// It is never called. The schema is built by an ordinary function written
// after PSIO_REFLECT, which must not get less for the early use above it.

namespace test_named_early
{
   struct Msg
   {
      std::uint32_t a = 7;
      std::uint16_t b = 9;

      static std::size_t early()
      {
         return psio::SchemaBuilder{}.insert<Msg>("message").build().types.size();
      }
   };
   PSIO_REFLECT(Msg, a, b)

   psio::Schema ordinary() { return psio::SchemaBuilder{}.insert<Msg>("message").build(); }
}  // namespace test_named_early

TEST_CASE("before reflect: an early use does not change a later one", "[schema_builder]")
{
   const psio::Schema schema = test_named_early::ordinary();

   CHECK(type_names(schema) == message_types);
   CHECK(hex(psio::to_pssz(schema)) == message_schema);
}
