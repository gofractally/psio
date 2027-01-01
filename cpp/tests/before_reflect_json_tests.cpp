// A record's own function that builds its schema, and the record written
// as JSON later in the same file.
//
// The function names psio::SchemaBuilder before the record is reflected
// (PSIO_REFLECT follows a record). That must not decide, for the rest of
// the file, that the record is not a reflected type: psio::to_json of it
// after PSIO_REFLECT must compile and write its members. This file is the
// test as much as its one case.

#include <psio/json.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_builder.hpp>

#include <catch.hpp>

#include <cstdint>
#include <string>

namespace test_early_then_json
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
}  // namespace test_early_then_json

TEST_CASE("before reflect: an early schema use leaves the record reflected", "[schema_builder]")
{
   CHECK(psio::to_json(test_early_then_json::Msg{}) == std::string{R"({"a":7,"b":9})"});
   // the record itself, its two members' types, the name it was given
   CHECK(test_early_then_json::Msg::early() == 4);
}
