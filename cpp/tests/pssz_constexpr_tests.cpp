// Tests for psio::to_pssz_constexpr — a value packed in a constant
// expression.
//
// The bytes must be those psio::to_pssz writes for the same value when the
// program runs. In a constant expression an object cannot be read as
// bytes, so every scalar is written from its value there; at run time it
// is copied. Each case below packs one value both ways and compares.

#include <psio/pssz.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_constexpr.hpp>

#include <catch.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace test_pcx
{
   enum class Color : std::uint16_t
   {
      red = 1,
      far = 0xfffe
   };

   // every scalar the writer tells from its value
   struct Scalars
   {
      std::int8_t   a = -2;
      std::int16_t  b = -300;
      std::int32_t  c = -70000;
      std::int64_t  d = std::numeric_limits<std::int64_t>::min();
      std::uint64_t e = 0xfedcba9876543210ull;
      bool          f = true;
      float         g = -1.5f;
      double        h = 6.02214076e23;
      Color         i = Color::far;
      std::uint8_t  j = 0xa5;
   };
   PSIO_REFLECT(Scalars, a, b, c, d, e, f, g, h, i, j)

   // lists of integers and of bytes, which the writer copies in one piece
   // at run time; an optional; an array
   struct Lists
   {
      std::string                  s = "text";
      std::vector<std::uint32_t>   w = {1, 0x80000000u, 0xffffffffu};
      std::vector<std::int16_t>    n = {-1, -32768, 7};
      std::optional<std::uint16_t> o = 0xabcd;
      std::array<std::uint16_t, 3> t = {1, 2, 0xffee};
      std::vector<std::byte>       y = {std::byte{0}, std::byte{0xff}};
      std::vector<std::uint8_t>    u = {0, 1, 0x7f, 0x80, 0xff};
      std::vector<std::int64_t>    q = {std::numeric_limits<std::int64_t>::min(), -1, 1};
   };
   PSIO_REFLECT(Lists, s, w, n, o, t, y, u, q)

   // lists of floats and of doubles: more than one element in a piece
   struct FloatLists
   {
      std::vector<float>    f    = {1.0f, -2.0f, 0.15625f};
      std::vector<double>   d    = {1.0, -2.5};
      std::array<float, 2>  pair = {3.5f, -0.0f};
      std::array<double, 3> trio = {std::numeric_limits<double>::infinity(), 1e-300, -1.0};
      std::vector<float>    none = {};
      std::vector<double>   one  = {6.02214076e23};
   };
   PSIO_REFLECT(FloatLists, f, d, pair, trio, none, one)
}  // namespace test_pcx

namespace
{
   // T{} packed in a constant expression, as an array of its size.
   template <typename T>
   struct packed
   {
      static constexpr std::vector<char> make() { return psio::to_pssz_constexpr(T{}); }
   };

   template <typename T>
   std::vector<char> constant_bytes_of()
   {
      static constexpr auto& bytes = psio::constant_bytes<packed<T>>;
      return {bytes.begin(), bytes.end()};
   }
}  // namespace

TEST_CASE("pssz constexpr: every scalar, the run-time writer's bytes", "[pssz][constexpr]")
{
   const std::vector<char> runtime = psio::to_pssz(test_pcx::Scalars{});

   REQUIRE(runtime.size() > 30);
   CHECK(constant_bytes_of<test_pcx::Scalars>() == runtime);
}

TEST_CASE("pssz constexpr: lists of integers and bytes, an optional, an array",
          "[pssz][constexpr]")
{
   CHECK(constant_bytes_of<test_pcx::Lists>() == psio::to_pssz(test_pcx::Lists{}));
}

TEST_CASE("pssz constexpr: lists of floats and of doubles", "[pssz][constexpr]")
{
   CHECK(constant_bytes_of<test_pcx::FloatLists>() == psio::to_pssz(test_pcx::FloatLists{}));

   // The elements of a list of floats, written out: IEEE 754 single
   // precision, low byte first. 1.0f is 3f800000, -2.0f is c0000000.
   struct two_floats
   {
      static constexpr std::vector<char> make()
      {
         return psio::to_pssz_constexpr(std::vector<float>{1.0f, -2.0f});
      }
   };
   const std::vector<char> expected = {'\x00', '\x00', '\x80', '\x3f',
                                       '\x00', '\x00', '\x00', '\xc0'};
   static constexpr auto&  made     = psio::constant_bytes<two_floats>;
   CHECK(std::vector<char>(made.begin(), made.end()) == expected);
   CHECK(psio::to_pssz(std::vector<float>{1.0f, -2.0f}) == expected);
}

// ─── The byte order ──────────────────────────────────────────────────
//
// The run-time writer copies a scalar's bytes as the platform holds them,
// so the compile-time writer tells them in the platform's order. The cases
// above hold that for the order of the platform the tests run on; the
// other order is held here, on the function that tells the bytes.

TEST_CASE("pssz constexpr: a scalar's bytes in the platform's order", "[pssz][constexpr]")
{
   static constexpr std::uint32_t         word  = 0x11223344u;
   static constexpr std::array<float, 2>  pair  = {1.0f, -2.0f};
   static constexpr std::array<double, 1> whole = {1.0};

   static constexpr auto told = [] {
      std::array<char, 28> out{};
      psio::detail::constant_bytes(out.data(), &word, 4, std::endian::little);
      psio::detail::constant_bytes(out.data() + 4, &word, 4, std::endian::big);
      psio::detail::constant_bytes(out.data() + 8, pair.data(), 8, std::endian::big);
      psio::detail::constant_bytes(out.data() + 16, whole.data(), 8, std::endian::big);
      psio::detail::constant_bytes(out.data() + 24, &word, 4);  // the platform's
      return out;
   }();

   const std::vector<char> expected = {
       '\x44', '\x33', '\x22', '\x11',                                   // low byte first
       '\x11', '\x22', '\x33', '\x44',                                   // high byte first
       '\x3f', '\x80', '\x00', '\x00', '\xc0', '\x00', '\x00', '\x00',   // 1.0f, -2.0f
       '\x3f', '\xf0', '\x00', '\x00', '\x00', '\x00', '\x00', '\x00'};  // 1.0
   CHECK(std::vector<char>(told.begin(), told.begin() + 24) == expected);

   // with no order named: what memcpy copies here
   std::array<char, 4> copied{};
   std::memcpy(copied.data(), &word, 4);
   CHECK(std::vector<char>(told.begin() + 24, told.end()) ==
         std::vector<char>(copied.begin(), copied.end()));
}
