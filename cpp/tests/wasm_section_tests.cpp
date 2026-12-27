// Tests for psio/wasm_section.hpp — bytes a wasm module carries outside its
// memory, as one frame in a custom section.
//
// The frame's bytes are written out in full here, and the sections the
// reader is given are built from that, not with the header's framed(): a
// change to the magic or the layout in the header fails these tests.

#include <psio/wasm_section.hpp>

#include <catch.hpp>

#include <array>
#include <cstdint>
#include <expected>
#include <span>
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

   const bytes magic = {0x7f, 'p', 's', 'i', 'o', '.', 's', 'e',
                        'c',  't', 'i', 'o', 'n', 0xc3, 0x28, 0x01};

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

   const bytes expected = {
       0x7f, 'p',  's',  'i',  'o',  '.',  's',  'e',  'c',  't',  'i',  'o',  'n',  0xc3, 0x28, 0x01,
       0x03, 0x00, 0x00, 0x00,  // the size of what follows
       0x01, 0x00, 0x02};
   CHECK(bytes(made.begin(), made.end()) == expected);
   CHECK(expected == frame({0x01, 0x00, 0x02}));
   STATIC_REQUIRE(made.size() == 20 + 3);
   STATIC_REQUIRE(psio::wasm_section::frame_head_size == 20);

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
         "reloc.DATA", "reloc..debug_info", "reloc.", ".debug_info", ".debug_line", ".debug_"})
   {
      INFO(name);
      CHECK(name_reserved(name));
      CHECK(!name_ok(name));
   }
   // names that only look like them
   for (const std::string_view name :
        {"names", "name.x", "my.name", "linking2", "producer", "target-features", "dylink.1",
         "reloc", "relocation", "debug_info", "x.debug_info", "psio.schema"})
   {
      INFO(name);
      CHECK(!name_reserved(name));
      CHECK(name_ok(name));
   }
   STATIC_REQUIRE(!name_ok("producers"));
   STATIC_REQUIRE(name_ok("psio.schema"));
}

// On a target that is not wasm the declaration is nothing: this file is
// compiled for the host, and the line below must cost it nothing.
static constexpr std::array<char, 2> host_bytes{'h', 'i'};
PSIO_WASM_SECTION("psio.test", host_bytes);
