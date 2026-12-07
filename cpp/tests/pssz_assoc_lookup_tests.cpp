// Lookup by key on the views of pssz maps and sets (lower_bound, find,
// contains, at, value_or), over frames given as hex.
//
// The frames and the expected indexes are those of the Rust test of the
// same lookups (rust/psio/tests/pssz_assoc_lookup.rs): a frame written by
// either language is searched by the other, in the order of the keys' `key`
// encoding (docs/key-spec.md). Each frame is also what this encoder writes
// for the same value.

#include <psio/pssz.hpp>
#include <psio/pssz_view.hpp>

#include <catch.hpp>

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace
{
   using Bytes = std::vector<char>;
   using namespace std::string_view_literals;

   Bytes unhex(std::string_view hex)
   {
      auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
      Bytes out;
      for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
         out.push_back(static_cast<char>(digit(hex[i]) << 4 | digit(hex[i + 1])));
      return out;
   }
   std::string hex(const Bytes& bytes)
   {
      static const char digits[] = "0123456789abcdef";
      std::string       out;
      for (char c : bytes)
      {
         out += digits[static_cast<unsigned char>(c) >> 4];
         out += digits[static_cast<unsigned char>(c) & 15];
      }
      return out;
   }
   template <typename T>
   Bytes pssz(const T& value)
   {
      auto encoded = psio::encode(psio::pssz{}, value);
      return Bytes(encoded.begin(), encoded.end());
   }
   template <typename T>
   using View = psio::view<T, psio::pssz, psio::storage::const_borrow>;

   // In the order of their `key` encoding: byte order, a prefix before what
   // it is a prefix of, an embedded NUL before every other continuation.
   const std::string_view names[] = {""sv, "a"sv, "a\0"sv, "aa"sv, "b"sv, "\xc3\xa9"sv};
}  // namespace

TEST_CASE("pssz lookup: a string-keyed map is searched in the order of its bytes",
          "[pssz][assoc][lookup]")
{
   using Map = std::map<std::string, std::uint32_t>;
   const std::string_view frame =
       "1800000024000000310000003f0000004d0000005a000000080000000800000000000000080000000800000001"
       "000000610800000008000000020000006100080000000800000003000000616108000000080000000400000062"
       "080000000800000005000000c3a9";
   Map map;
   for (std::uint32_t i = 0; i < std::size(names); ++i)
      map.emplace(std::string(names[i]), i);
   CHECK(hex(pssz(map)) == frame);

   const Bytes bytes = unhex(frame);
   View<Map>   view{std::span<const char>{bytes}};
   REQUIRE(view.size() == std::size(names));
   for (std::size_t i = 0; i < std::size(names); ++i)
   {
      INFO("entry " << i);
      CHECK(view[i].template get<0>().view_() == names[i]);
      CHECK(view.lower_bound(names[i]) == i);
      CHECK(view.find(names[i]) == i);
      CHECK(view.contains(names[i]));
      auto value = view.at(names[i]);
      REQUIRE(value);
      CHECK(*value == i);
      CHECK(view.value_or(names[i], 99u) == i);
      // a key given as the key type itself
      CHECK(view.find(std::string(names[i])) == i);
   }
   // Keys that are not there: where they would be.
   const struct
   {
      std::string_view name;
      std::size_t      at;
   } absent[] = {{"\0"sv, 1},   {"0"sv, 1},  {"a\0\0"sv, 3}, {"a\x01"sv, 3},      {"ab"sv, 4},
                 {"az"sv, 4},   {"c"sv, 5},  {"z"sv, 5},     {"\xc3\xa9 "sv, 6}, {"\xef\xbf\xbf"sv, 6}};
   for (const auto& [name, at] : absent)
   {
      INFO("absent " << hex(Bytes(name.begin(), name.end())));
      CHECK(view.lower_bound(name) == at);
      CHECK(view.find(name) == view.size());
      CHECK(!view.contains(name));
      CHECK(!view.at(name));
      CHECK(view.value_or(name, 99u) == 99u);
   }
}

TEST_CASE("pssz lookup: integer keys are searched in numeric order", "[pssz][assoc][lookup]")
{
   {
      // Signed: the order is not that of the little-endian bytes on the wire.
      using Map = std::map<std::int32_t, std::string>;
      const std::string_view frame =
          "140000002200000030000000400000005100000008000000fbffffff080000006d3508000000ffffffff0800"
          "00006d310800000000000000080000007a65726f080000000300000008000000746872656508000000e80300"
          "00080000006b";
      const Map map{{-5, "m5"}, {-1, "m1"}, {0, "zero"}, {3, "three"}, {1000, "k"}};
      CHECK(hex(pssz(map)) == frame);
      const Bytes bytes = unhex(frame);
      View<Map>   view{std::span<const char>{bytes}};
      std::size_t i = 0;
      for (const auto& [k, v] : map)
      {
         CHECK(view.find(k) == i);
         CHECK(view.value_or(k, std::string("?")) == v);
         ++i;
      }
      const std::pair<std::int32_t, std::size_t> absent[] = {
          {std::numeric_limits<std::int32_t>::min(), 0}, {-6, 0}, {-4, 1}, {-2, 1}, {1, 3}, {2, 3},
          {4, 4}, {999, 4}, {1001, 5}, {std::numeric_limits<std::int32_t>::max(), 5}};
      for (const auto& [k, at] : absent)
      {
         INFO(k);
         CHECK(view.lower_bound(k) == at);
         CHECK(view.find(k) == view.size());
         CHECK(!view.at(k));
      }
   }
   {
      using Map = std::map<std::uint64_t, std::uint8_t>;
      const std::string_view frame =
          "100000001a000000240000002e0000000901000000000000000109ff0000000000000002090001000000000000"
          "0309000000000001000004";
      const Map map{{1, 1}, {255, 2}, {256, 3}, {std::uint64_t{1} << 40, 4}};
      CHECK(hex(pssz(map)) == frame);
      const Bytes bytes = unhex(frame);
      View<Map>   view{std::span<const char>{bytes}};
      const struct
      {
         std::uint64_t key;
         std::size_t   at;
         bool          found;
      } probes[] = {{0, 0, false},   {1, 0, true},   {2, 1, false},
                    {255, 1, true},  {256, 2, true}, {257, 3, false},
                    {std::uint64_t{1} << 40, 3, true},
                    {std::numeric_limits<std::uint64_t>::max(), 4, false}};
      for (const auto& p : probes)
      {
         INFO(p.key);
         CHECK(view.lower_bound(p.key) == p.at);
         CHECK(view.contains(p.key) == p.found);
         auto value = view.at(p.key);
         CHECK(static_cast<bool>(value) == p.found);
         if (value && p.found)
            CHECK(*value == map.at(p.key));
      }
   }
}

TEST_CASE("pssz lookup: a set is searched like the keys of a map", "[pssz][assoc][lookup]")
{
   {
      using Set = std::set<std::string>;
      const std::string_view frame =
          "1800000018000000190000001b0000001d0000001e000000616100616162c3a9";
      Set set;
      for (auto name : names)
         set.emplace(name);
      CHECK(hex(pssz(set)) == frame);
      const Bytes bytes = unhex(frame);
      View<Set>   view{std::span<const char>{bytes}};
      for (std::size_t i = 0; i < std::size(names); ++i)
      {
         CHECK(view.find(names[i]) == i);
         CHECK(view[i].view_() == names[i]);
      }
      CHECK(view.lower_bound("ab"sv) == 4);
      CHECK(!view.contains("ab"sv));
      CHECK(view.find("ab"sv) == view.size());
   }
   {
      using Set = std::set<std::uint16_t>;
      const std::string_view frame = "030009002c01";
      const Set              set{3, 9, 300};
      CHECK(hex(pssz(set)) == frame);
      const Bytes bytes = unhex(frame);
      View<Set>   view{std::span<const char>{bytes}};
      CHECK(view.find(std::uint16_t{9}) == 1);
      CHECK(view.find(std::uint16_t{10}) == view.size());
      CHECK(view.lower_bound(std::uint16_t{10}) == 2);
      CHECK(view.lower_bound(std::uint16_t{301}) == 3);
   }
}

TEST_CASE("pssz lookup: a key type with no comparison in place is searched by its key encoding",
          "[pssz][assoc][lookup]")
{
   using Key = std::tuple<std::uint32_t, std::string>;
   using Map = std::map<Key, std::uint8_t>;
   const std::string_view frame =
       "10000000260000003c00000051000000050000000500000000080000000100000008000000610500000005000000"
       "0108000000010000000800000062050000000500000002080000000200000008000000050000000500000003080000"
       "002c0100000800000078";
   const Map map{{{1, "a"}, 0}, {{1, "b"}, 1}, {{2, ""}, 2}, {{300, "x"}, 3}};
   CHECK(hex(pssz(map)) == frame);
   const Bytes bytes = unhex(frame);
   View<Map>   view{std::span<const char>{bytes}};
   std::size_t i = 0;
   for (const auto& [k, v] : map)
   {
      CHECK(view.find(k) == i);
      CHECK(view.value_or(k, std::uint8_t{99}) == v);
      ++i;
   }
   const std::pair<Key, std::size_t> absent[] = {
       {{0, "z"}, 0}, {{1, "aa"}, 1}, {{1, "c"}, 2}, {{2, "a"}, 3}, {{301, ""}, 4}};
   for (const auto& [k, at] : absent)
   {
      CHECK(view.lower_bound(k) == at);
      CHECK(!view.contains(k));
   }
}

TEST_CASE("pssz lookup: an empty map and a map of one", "[pssz][assoc][lookup]")
{
   using Map = std::map<std::string, std::uint32_t>;
   {
      const Bytes bytes = pssz(Map{});
      View<Map>   view{std::span<const char>{bytes}};
      CHECK(view.lower_bound("a"sv) == 0);
      CHECK(view.find("a"sv) == view.size());
      CHECK(!view.contains(""sv));
      CHECK(!view.at("a"sv));
   }
   {
      const Bytes bytes = pssz(Map{{"m", 9}});
      View<Map>   view{std::span<const char>{bytes}};
      CHECK(view.lower_bound("a"sv) == 0);
      CHECK(view.lower_bound("m"sv) == 0);
      CHECK(view.lower_bound("z"sv) == 1);
      auto value = view.at("m"sv);
      REQUIRE(value);
      CHECK(*value == 9);
   }
}
