// A record's own function that packs the record.
//
// PSIO_REFLECT follows a record, so `psio::to_pssz(*this)` inside the record
// names the packer before the record is reflected. It must compile and
// write the record's bytes: this file is the test as much as its one case.

#include <psio/pssz.hpp>
#include <psio/reflect.hpp>

#include <catch.hpp>

#include <cstdint>
#include <vector>

namespace test_own_pack
{
   struct Msg
   {
      std::uint32_t a = 7;
      std::uint16_t b = 9;

      std::vector<char> pack() const { return psio::to_pssz(*this); }
   };
   PSIO_REFLECT(Msg, a, b)
}  // namespace test_own_pack

TEST_CASE("before reflect: a record's own function packs it", "[pssz]")
{
   // one byte for the size of the fixed part, then a and b
   const std::vector<char> expected = {'\x06', '\x07', '\x00', '\x00', '\x00', '\x09', '\x00'};

   CHECK(test_own_pack::Msg{}.pack() == expected);
   // the same bytes as a call after PSIO_REFLECT
   CHECK(psio::to_pssz(test_own_pack::Msg{}) == expected);
}
