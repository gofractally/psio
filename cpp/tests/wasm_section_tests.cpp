// Tests for psio/wasm_section.hpp — bytes a wasm module carries outside its
// memory, as one frame in a custom section.
//
// The frame's bytes are written out in full in
// conformance/wasm-section-frame.bin (the frame of the three bytes
// 01 00 02), which the Rust tests read too
// (rust/psio/tests/wasm_section.rs). The sections the reader is given are
// built from that file, not with the header's framed(): a change to the
// magic or the layout in the header fails these tests.
//
// PSIO_WASM_SECTION itself is compiled by wasm_section_fail.cpp, in the
// places it may stand and the places it may not, for the host. No test
// here compiles it for a wasm target: the assembler text is read in this
// file as an assembler reads it, not by one.

#include <psio/wasm_section.hpp>

#include <catch.hpp>

#include <array>
#include <cstdint>
#include <expected>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
   using bytes = std::vector<std::uint8_t>;

   bytes of(std::string_view text) { return {text.begin(), text.end()}; }

   bytes operator+(bytes a, const bytes& b)
   {
      a.insert(a.end(), b.begin(), b.end());
      return a;
   }

   // The frame both languages are held by: 16 bytes of magic, the size 3
   // as four bytes, the bytes 01 00 02.
   bytes pinned_frame()
   {
      std::ifstream file(PSIO_WASM_SECTION_FRAME, std::ios::binary);
      if (!file)
         throw std::runtime_error("cannot read " PSIO_WASM_SECTION_FRAME);
      const bytes read{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
      if (read.size() != 23)
         throw std::runtime_error(PSIO_WASM_SECTION_FRAME " is not the 23 bytes of the frame");
      return read;
   }

   const bytes pinned = pinned_frame();
   const bytes magic(pinned.begin(), pinned.begin() + 16);

   bytes u32le(std::uint32_t v)
   {
      return {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8),
              static_cast<std::uint8_t>(v >> 16), static_cast<std::uint8_t>(v >> 24)};
   }

   // A frame, written out: the magic, the size of what follows, the bytes.
   bytes frame(const bytes& contents)
   {
      return magic + u32le(static_cast<std::uint32_t>(contents.size())) + contents;
   }

   auto take(const bytes& section)
   {
      return psio::wasm_section::unframed(std::span<const std::uint8_t>{section});
   }

   template <typename Result>
   bool refused_for(const Result& result, std::string_view words)
   {
      return !result && result.error().find(words) != std::string::npos;
   }
}  // namespace

TEST_CASE("wasm section: a frame is the magic, the size, the bytes", "[wasm_section]")
{
   static constexpr std::array<char, 3> contents{'\x01', '\x00', '\x02'};
   static constexpr auto                made = psio::wasm_section::framed(contents);

   const bytes& expected = pinned;
   CHECK(bytes(made.begin(), made.end()) == expected);
   CHECK(bytes(psio::wasm_section::frame_magic.begin(), psio::wasm_section::frame_magic.end()) ==
         magic);
   STATIC_REQUIRE(made.size() == 20 + 3);
   // Not a check of the header: the helper of this file, which the cases
   // below build their sections with, gives the bytes of the shared file.
   REQUIRE(expected == frame({0x01, 0x00, 0x02}));

   static constexpr auto nothing = psio::wasm_section::framed(std::array<char, 0>{});
   CHECK(bytes(nothing.begin(), nothing.end()) == frame({}));
}

TEST_CASE("wasm section: one frame that is the whole section is taken", "[wasm_section]")
{
   // every byte value, a run of zeros, and a copy of the magic inside
   bytes contents;
   for (int i = 0; i < 256; ++i)
      contents.push_back(static_cast<std::uint8_t>(i));
   contents.insert(contents.end(), 64, 0);
   contents = contents + magic + of("tail");

   const bytes section = frame(contents);
   const auto  result  = take(section);
   REQUIRE(result);
   CHECK(bytes(result->begin(), result->end()) == contents);
   // a view into the section, not a copy
   CHECK(result->data() == section.data() + 20);

   const auto empty = take(frame({}));
   REQUIRE(empty);
   CHECK(empty->empty());

   // what framed() makes, unframed() takes, in a constant expression too
   static constexpr auto made = psio::wasm_section::framed(std::array<char, 2>{'o', 'k'});
   STATIC_REQUIRE(psio::wasm_section::unframed(std::span<const char>{made}).has_value());
   STATIC_REQUIRE(psio::wasm_section::unframed(std::span<const char>{made})->size() == 2);
}

TEST_CASE("wasm section: two frames joined are refused", "[wasm_section]")
{
   // What a linker makes of two declarations of one section: the contents
   // of the one, then the contents of the other.
   const bytes one = frame(of("first"));
   const bytes two = frame(of("second, longer"));

   CHECK(take(one));  // the control
   CHECK(refused_for(take(one + two), "declared more than once"));
   CHECK(refused_for(take(two + one), "declared more than once"));
   CHECK(refused_for(take(one + one), "declared more than once"));
   CHECK(refused_for(take(one + one + one), "declared more than once"));
}

TEST_CASE("wasm section: a frame longer or shorter than the section is refused", "[wasm_section]")
{
   const bytes whole = frame(of("contents"));
   REQUIRE(take(whole));  // the control

   SECTION("the section ends before the frame does")
   {
      bytes cut = whole;
      cut.pop_back();
      CHECK(refused_for(take(cut), "cut short"));
      CHECK(refused_for(take(magic + u32le(9) + of("contents")), "cut short"));
      CHECK(refused_for(take(magic + u32le(0xffffffffu)), "cut short"));
   }
   SECTION("the section goes on after the frame")
   {
      CHECK(refused_for(take(whole + bytes{0}), "bytes after the frame"));
      CHECK(refused_for(take(magic + u32le(7) + of("contents")), "bytes after the frame"));
      CHECK(refused_for(take(frame({}) + of("x")), "bytes after the frame"));
   }
   SECTION("too short to be a frame at all")
   {
      CHECK(refused_for(take({}), "too short"));
      CHECK(refused_for(take(magic), "too short"));
      CHECK(refused_for(take(magic + bytes{0, 0, 0}), "too short"));
   }
   SECTION("bytes that begin with something else")
   {
      bytes other = whole;
      other[15] ^= 0xff;
      CHECK(refused_for(take(other), "magic"));
      CHECK(refused_for(take(of("bare bytes of some other tool, no frame")), "magic"));
   }
}

TEST_CASE("wasm section: the assembler text that places a section", "[wasm_section]")
{
   static constexpr std::array<char, 4> contents{'h', '\0', '\x7f', '\xff'};
   static constexpr auto text = psio::wasm_section::assembler_text("n-1:x.y", contents);

   // The last line leaves the section: assembler text that follows in the
   // file must not be written into it.
   CHECK(std::string(text.begin(), text.end()) ==
         ".section \".custom_section.n-1:x.y\",\"\",@\n"
         ".ascii \"\\150\\000\\177\\377\"\n"
         ".section .text,\"\",@\n");

   STATIC_REQUIRE(psio::wasm_section::name_ok("psio.schema"));
   STATIC_REQUIRE(psio::wasm_section::name_ok("component-type:x"));
   STATIC_REQUIRE(!psio::wasm_section::name_ok(""));
   STATIC_REQUIRE(!psio::wasm_section::name_ok("two words"));
   STATIC_REQUIRE(!psio::wasm_section::name_ok("a\"b"));
   STATIC_REQUIRE(!psio::wasm_section::name_ok("a\\b"));
   STATIC_REQUIRE(!psio::wasm_section::name_ok(std::string_view{"a\0b", 3}));
}

TEST_CASE("wasm section: the names the toolchain owns are refused", "[wasm_section]")
{
   using psio::wasm_section::name_ok;
   using psio::wasm_section::name_reserved;

   // sections the compiler and the linker write, and the linker reads
   for (const std::string_view name :
        {"name", "linking", "producers", "target_features", "dylink", "dylink.0", "reloc.CODE",
         "reloc.DATA", "reloc..debug_info", "reloc.", ".debug_info", ".debug_line", ".debug_",
         ".llvmbc", ".llvmcmd", "build_id"})
   {
      INFO(name);
      CHECK(name_reserved(name));
      CHECK(!name_ok(name));
   }
   // names that only look like them
   for (const std::string_view name :
        {"names", "name.x", "my.name", "linking2", "producer", "target-features", "dylink.1",
         "reloc", "relocation", "debug_info", "x.debug_info", "psio.schema", "llvmbc",
         ".llvmbc2", ".llvm", "build_id.x", "build-id", "my.build_id"})
   {
      INFO(name);
      CHECK(!name_reserved(name));
      CHECK(name_ok(name));
   }
   STATIC_REQUIRE(!name_ok("producers"));
   STATIC_REQUIRE(name_ok("psio.schema"));
}

TEST_CASE("wasm section: every byte value goes through the escape", "[wasm_section]")
{
   static constexpr auto every = []
   {
      std::array<char, 256> out{};
      for (std::size_t i = 0; i < out.size(); ++i)
         out[i] = static_cast<char>(static_cast<unsigned char>(i));
      return out;
   }();
   static constexpr auto  text = psio::wasm_section::assembler_text("psio.test", every);
   const std::string_view all{text.data(), text.size()};

   const std::string_view before = ".section \".custom_section.psio.test\",\"\",@\n.ascii \"";
   const std::string_view after  = "\"\n.section .text,\"\",@\n";
   REQUIRE(all.starts_with(before));
   REQUIRE(all.ends_with(after));
   const std::string_view quoted =
       all.substr(before.size(), all.size() - before.size() - after.size());

   // Read here as an assembler reads it, and not with the header: between
   // the quotes each byte is a backslash and three octal digits, so no
   // byte of the contents can end the string or the line.
   REQUIRE(quoted.size() == 4 * every.size());
   bytes read;
   for (std::size_t at = 0; at < quoted.size(); at += 4)
   {
      REQUIRE(quoted[at] == '\\');
      unsigned value = 0;
      for (std::size_t digit = 1; digit < 4; ++digit)
      {
         const char c = quoted[at + digit];
         REQUIRE((c >= '0' && c <= '7'));
         value = value * 8 + static_cast<unsigned>(c - '0');
      }
      REQUIRE(value < 256);
      read.push_back(static_cast<std::uint8_t>(value));
   }
   bytes expected;
   for (int i = 0; i < 256; ++i)
      expected.push_back(static_cast<std::uint8_t>(i));
   CHECK(read == expected);
}

TEST_CASE("wasm section: bytes that begin with the magic are taken whole", "[wasm_section]")
{
   // A second frame is looked for after the bytes the first one counts,
   // never inside them: the bytes of a frame may be anything, the magic
   // and a whole frame included.
   for (const bytes& contents :
        {magic, magic + of("x"), magic + magic, magic + u32le(0), frame({}), frame(of("inner")),
         frame(of("one")) + frame(of("two"))})
   {
      INFO(contents.size());
      const bytes section = frame(contents);
      const auto  result  = take(section);
      REQUIRE(result);
      CHECK(bytes(result->begin(), result->end()) == contents);
   }

   // a frame made by framed() as the bytes of another
   static constexpr auto inner = psio::wasm_section::framed(std::array<char, 2>{'i', 'n'});
   static constexpr auto outer = psio::wasm_section::framed(inner);
   const auto            first = psio::wasm_section::unframed(std::span<const char>{outer});
   REQUIRE(first);
   CHECK(bytes(first->begin(), first->end()) == bytes(inner.begin(), inner.end()));
   const auto second = psio::wasm_section::unframed(*first);
   REQUIRE(second);
   CHECK(bytes(second->begin(), second->end()) == of("in"));
}

TEST_CASE("wasm section: every byte of the size is written and read", "[wasm_section]")
{
   // framed() with a size whose second byte is not zero, and one whose
   // third is not. (The fourth needs sixteen megabytes in an array: no
   // test here holds it for framed().)
   static constexpr std::array<char, 300> small = []
   {
      std::array<char, 300> out{};
      for (std::size_t i = 0; i < out.size(); ++i)
         out[i] = static_cast<char>(static_cast<unsigned char>(i * 7 + 1));
      return out;
   }();
   static constexpr auto made_small = psio::wasm_section::framed(small);
   const bytes           small_bytes(small.begin(), small.end());
   CHECK(bytes(made_small.begin(), made_small.end()) ==
         magic + bytes{0x2c, 0x01, 0x00, 0x00} + small_bytes);
   CHECK(bytes(made_small.begin(), made_small.end()) == frame(small_bytes));

   std::array<char, 70'000> large{};
   for (std::size_t i = 0; i < large.size(); ++i)
      large[i] = static_cast<char>(static_cast<unsigned char>(i * 13 + 5));
   const auto  made_large = psio::wasm_section::framed(large);
   const bytes large_bytes(large.begin(), large.end());
   CHECK(bytes(made_large.begin(), made_large.end()) ==
         magic + bytes{0x70, 0x11, 0x01, 0x00} + large_bytes);

   // unframed() takes each of them whole
   for (const bytes& contents : {small_bytes, large_bytes})
   {
      INFO(contents.size());
      const bytes section = frame(contents);
      const auto  result  = take(section);
      REQUIRE(result);
      CHECK(bytes(result->begin(), result->end()) == contents);
   }

   // The two high bytes of the size are part of it. A size of 8 with one
   // of them set is not 8: the 8 bytes that follow are a section cut
   // short, and a reader that left the high bytes out would take them.
   const bytes eight = of("12345678");
   REQUIRE(take(magic + u32le(8) + eight));  // the control
   CHECK(refused_for(take(magic + u32le(0x00000108u) + eight), "cut short"));
   CHECK(refused_for(take(magic + u32le(0x00010008u) + eight), "cut short"));
   CHECK(refused_for(take(magic + u32le(0x01000008u) + eight), "cut short"));
   CHECK(refused_for(take(magic + u32le(0x80000008u) + eight), "cut short"));
   CHECK(refused_for(take(magic + u32le(0x00010008u) + eight), "65544 bytes follow"));
   CHECK(refused_for(take(magic + u32le(0x01000008u) + eight), "16777224 bytes follow"));

   // and a size whose fourth byte is set is read where it stands
   bytes huge = magic + bytes{0x03, 0x00, 0x00, 0x01};
   huge.resize(huge.size() + 0x01000003u, 0x5a);
   const auto taken = take(huge);
   REQUIRE(taken);
   CHECK(taken->size() == 0x01000003u);
   CHECK(taken->data() == huge.data() + 20);
   huge.pop_back();
   CHECK(refused_for(take(huge), "cut short"));
   huge.push_back(0x5a);
   huge.push_back(0x5a);
   CHECK(refused_for(take(huge), "bytes after the frame"));
}

TEST_CASE("wasm section: the characters and the length of a name", "[wasm_section]")
{
   using psio::wasm_section::name_ok;

   // characters that would end the line or the string of the assembler
   // text, or that are not ASCII at all
   STATIC_REQUIRE(!name_ok("a\nb"));
   STATIC_REQUIRE(!name_ok("a\tb"));
   STATIC_REQUIRE(!name_ok("a\rb"));
   STATIC_REQUIRE(!name_ok("a\x7f"));
   STATIC_REQUIRE(!name_ok("a\x80"));
   STATIC_REQUIRE(!name_ok("a\xff"));
   STATIC_REQUIRE(!name_ok("\nab"));
   STATIC_REQUIRE(!name_ok("ab\n"));
   // the first and the last that are taken
   STATIC_REQUIRE(!name_ok("a\x20"));
   STATIC_REQUIRE(name_ok("a\x21"));
   STATIC_REQUIRE(name_ok("a\x7e"));

   // Each byte value in turn as one character of a name: 94 are printable
   // ASCII without the space, and two of those are the quote and the
   // backslash.
   int taken = 0;
   for (int value = 0; value < 256; ++value)
   {
      const char        c = static_cast<char>(static_cast<unsigned char>(value));
      const std::string in_the_middle{'a', c, 'b'};
      const std::string first{c, 'a', 'b'};
      const std::string last{'a', 'b', c};
      INFO(value);
      CHECK(name_ok(first) == name_ok(in_the_middle));
      CHECK(name_ok(last) == name_ok(in_the_middle));
      if (name_ok(in_the_middle))
      {
         ++taken;
         CHECK(value >= 0x21);
         CHECK(value <= 0x7e);
      }
   }
   CHECK(taken == 92);

   // the length: 128 characters and no more
   CHECK(name_ok(std::string(127, 'n')));
   CHECK(name_ok(std::string(128, 'n')));
   CHECK(!name_ok(std::string(129, 'n')));
   CHECK(!name_ok(std::string(1000, 'n')));
}
