#pragma once
//
// psio/wasm_section.hpp — bytes a wasm module carries outside its memory.
//
// A custom section is bytes of a wasm module file that no memory of the
// module holds. PSIO_WASM_SECTION puts bytes a constant expression made
// into one, from the compiler:
//
//    PSIO_WASM_SECTION("psio.schema", psio::interface_schema_constant<my_api>);
//
// at namespace scope, in ONE translation unit of the program. The bytes
// become the text of a file-scope asm declaration that names the section
// (`.section .custom_section.NAME`, `.ascii`): the compiler's assembler
// writes the section into the object file and the linker copies it to the
// module. They are in no data segment at any point, the module's memory
// layout is what it is without them, and no step runs after linking.
//
// THE FRAME. The contents of the section are one frame and nothing else:
//
//    frame_magic   16 bytes
//    size          u32, little-endian: the number of bytes that follow
//    bytes
//
// A linker joins, without a word, the contents of sections of one name
// from different object files: two declarations give a section that holds
// two frames, one after the other. So a section is read with unframed(),
// which takes it only if it is exactly one frame that covers the whole
// section, and refuses anything else in words: a second frame, a section
// cut short, bytes after the frame, another magic.
//
// The frame is stated in this header and nowhere else: framed() writes it
// and unframed() reads it. A program in another language writes the same
// frame as its section's contents.
//
// Targets. PSIO_WASM_SECTION places a section on a wasm target only, and
// there needs a compiler that takes a constant expression as the text of
// an asm declaration (clang 21; an older clang is told so at the
// declaration). On any other target it places nothing, and compiles only
// where it would on a wasm target: at namespace scope.
// The declaration leaves the assembler in the text section, where it is
// when a file begins, and not in a section that assembler text above it
// had opened: assembler text of the program's own that follows a
// PSIO_WASM_SECTION says again which section it is for.
// framed() and unframed() are constexpr functions on every target, for a
// program to call when it runs too. assembler_text() is consteval on
// every target: the compiler alone calls it.

#include <psio/detail/decimal.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <span>
#include <string>
#include <string_view>

namespace psio::wasm_section
{
   inline constexpr std::array<unsigned char, 16> frame_magic = {
       0x7f, 'p', 's', 'i', 'o', '.', 's', 'e', 'c', 't', 'i', 'o', 'n', 0xc3, 0x28, 0x01};

   // The magic and the size: what a frame has before its bytes.
   inline constexpr std::size_t frame_head_size = frame_magic.size() + 4;

   inline constexpr std::size_t max_name_size = 128;

   // A section name the toolchain owns: the compiler and the linker write
   // sections of these names themselves, and the linker reads them. Bytes
   // a program declared under one are joined to the toolchain's or read as
   // its own: the link fails with a message about something else
   // ("name", "linking", "target_features", "dylink", "dylink.0",
   // "reloc.*"), the linker stops ("producers"), the debug information is
   // spoiled without a word (".debug_*"), the linker drops the section
   // without a word (".llvmbc", ".llvmcmd"), or the module has two
   // sections of the name, the linker's own after the program's
   // ("build_id", in a link that asks for one).
   [[nodiscard]] constexpr bool name_reserved(std::string_view name) noexcept
   {
      for (const std::string_view own :
           {"name", "linking", "producers", "target_features", "dylink", "dylink.0", ".llvmbc",
            ".llvmcmd", "build_id"})
         if (name == own)
            return true;
      return name.starts_with("reloc.") || name.starts_with(".debug_");
   }

   // A section name PSIO_WASM_SECTION takes: printable ASCII without a
   // space, a quote or a backslash (it is written inside a quoted string of
   // assembler text), of at most max_name_size characters, and not a name
   // the toolchain owns.
   //
   // The names other tools read are not refused: "sourceMappingURL",
   // "external_debug_info", "metadata.code.branch_hint", "__llvm_covfun",
   // "component-type:...", or ".text" and ".data" as the name of a custom
   // section. The linker does nothing with them, the section reaches the
   // module, and a tool that reads it would read the frame. The name is
   // the program's to choose: one of its own.
   [[nodiscard]] constexpr bool name_ok(std::string_view name) noexcept
   {
      if (name.empty() || name.size() > max_name_size)
         return false;
      for (const char c : name)
         if (c < 0x21 || c > 0x7e || c == '"' || c == '\\')
            return false;
      return !name_reserved(name);
   }

   namespace detail
   {
      // Reached in a constant expression by a section name the toolchain
      // owns (name_reserved), by any other name that name_ok refuses, or
      // by bytes whose number does not fit the frame's size: not
      // constexpr, so the compiler names them. (Defined, as every function
      // that is named must be. Only the last can be reached when a program
      // runs, by framed() of more bytes than a frame's size can say: it
      // stops the program.)
      [[noreturn]] inline void section_name_belongs_to_the_toolchain() { std::abort(); }
      [[noreturn]] inline void section_name_is_not_usable() { std::abort(); }
      [[noreturn]] inline void section_bytes_do_not_fit_a_frame() { std::abort(); }
   }  // namespace detail

   // `bytes` as the one frame of a section.
   template <std::size_t Size>
   [[nodiscard]] constexpr std::array<char, frame_head_size + Size> framed(
       const std::array<char, Size>& bytes)
   {
      if (Size > 0xffffffffu)
         detail::section_bytes_do_not_fit_a_frame();
      std::array<char, frame_head_size + Size> out{};
      std::size_t                              at = 0;
      for (const unsigned char byte : frame_magic)
         out[at++] = static_cast<char>(byte);
      for (int shift = 0; shift < 32; shift += 8)
         out[at++] = static_cast<char>(static_cast<unsigned char>((Size >> shift) & 0xff));
      for (const char c : bytes)
         out[at++] = c;
      return out;
   }

   // The bytes of a section that is exactly one frame; otherwise, in
   // words, why it is not taken. The bytes are a view into `section`.
   template <typename Byte>
      requires(sizeof(Byte) == 1)
   [[nodiscard]] constexpr std::expected<std::span<const Byte>, std::string> unframed(
       std::span<const Byte> section)
   {
      using ::psio::detail::decimal;
      const auto refuse = [](std::string why) { return std::unexpected(std::move(why)); };
      const auto begins_with_magic = [](std::span<const Byte> at)
      {
         if (at.size() < frame_magic.size())
            return false;
         for (std::size_t i = 0; i < frame_magic.size(); ++i)
            if (static_cast<unsigned char>(at[i]) != frame_magic[i])
               return false;
         return true;
      };

      if (section.size() < frame_head_size)
         return refuse("the section is " + decimal(section.size()) +
                       " bytes: too short to be a frame, whose magic and size are " +
                       decimal(frame_head_size));
      if (!begins_with_magic(section))
         return refuse("the section does not begin with the frame's magic");

      std::size_t size = 0;
      for (std::size_t i = 0; i < 4; ++i)
         size |= std::size_t{static_cast<unsigned char>(section[frame_magic.size() + i])} << (8 * i);

      const std::size_t after = section.size() - frame_head_size;
      if (size > after)
         return refuse("the frame says " + decimal(size) + " bytes follow and the section has " +
                       decimal(after) + ": it is cut short");
      if (size < after)
      {
         if (begins_with_magic(section.subspan(frame_head_size + size)))
            return refuse("a second frame follows the first: the section was declared more "
                          "than once in the program, and the linker joined the declarations");
         return refuse("the frame says " + decimal(size) + " bytes follow and the section has " +
                       decimal(after) + ": there are bytes after the frame");
      }
      return section.subspan(frame_head_size);
   }

   // The assembler text that makes `contents` the contents of the custom
   // section `name` of the object file being compiled. For the compiler
   // only (consteval): it is the text of an asm declaration, and a name
   // that cannot be used stops the compilation there.
   template <std::size_t NameSize, std::size_t Size>
   [[nodiscard]] consteval auto assembler_text(const char (&name)[NameSize],
                                               const std::array<char, Size>& contents)
   {
      constexpr std::string_view open  = ".section \".custom_section.";
      constexpr std::string_view begin = "\",\"\",@\n.ascii \"";
      // The text ends by leaving the section it opened. Without that the
      // assembler stays in it, and assembler text later in the file (a
      // file-scope asm declaration with no section directive of its own)
      // is written into it. It goes back to the text section, the one the
      // assembler is in when a file begins: the wasm assembler has no
      // .pushsection / .popsection / .previous, and its .text does
      // nothing.
      constexpr std::string_view close = "\"\n.section .text,\"\",@\n";

      const std::string_view section{name, NameSize - 1};
      if (name_reserved(section))
         detail::section_name_belongs_to_the_toolchain();
      else if (!name_ok(section))
         detail::section_name_is_not_usable();

      // every byte as a backslash and three octal digits
      std::array<char, open.size() + (NameSize - 1) + begin.size() + 4 * Size + close.size()> out{};
      std::size_t at = 0;
      for (const char c : open)
         out[at++] = c;
      for (const char c : section)
         out[at++] = c;
      for (const char c : begin)
         out[at++] = c;
      for (const char c : contents)
      {
         const auto byte = static_cast<unsigned char>(c);
         out[at++]       = '\\';
         out[at++]       = static_cast<char>('0' + ((byte >> 6) & 7));
         out[at++]       = static_cast<char>('0' + ((byte >> 3) & 7));
         out[at++]       = static_cast<char>('0' + (byte & 7));
      }
      for (const char c : close)
         out[at++] = c;
      return out;
   }
}  // namespace psio::wasm_section

// The custom section NAME (a string literal) of this program, holding
// BYTES (a std::array<char, N> a constant expression made) as one frame.
// At namespace scope, once in a program.
//
// Inside a function or a class it does not compile, on any target: the
// declaration begins with one that is allowed at namespace scope only (a
// linkage specification that holds nothing), and the compiler's error
// names the macro below. In a function it would otherwise be an asm
// statement on a wasm target, and its section lines would cut the
// function's code: a module that links and does not validate.
#define PSIO_WASM_SECTION_AT_NAMESPACE_SCOPE_ONLY extern "C++" {}
#if defined(__wasm__) && defined(__clang__) && __clang_major__ < 21
// An older clang takes a string literal only as the text of an asm
// declaration. Its own error at the declaration does not say what is
// missing ("expected string literal in 'asm'"); this one does. The rest
// of the header is as usable with it as with any compiler.
#define PSIO_WASM_SECTION(NAME, BYTES)                                                    \
   PSIO_WASM_SECTION_AT_NAMESPACE_SCOPE_ONLY                                              \
   static_assert(false, "PSIO_WASM_SECTION needs clang 21 or later: it gives the "       \
                        "compiler a constant expression as the text of an asm "           \
                        "declaration")
#elif defined(__wasm__)
#define PSIO_WASM_SECTION(NAME, BYTES)                                                    \
   PSIO_WASM_SECTION_AT_NAMESPACE_SCOPE_ONLY                                              \
   asm((::psio::wasm_section::assembler_text(NAME, ::psio::wasm_section::framed(BYTES))))
#else
#define PSIO_WASM_SECTION(NAME, BYTES)                                                    \
   PSIO_WASM_SECTION_AT_NAMESPACE_SCOPE_ONLY                                              \
   static_assert(true, "a wasm custom section: nothing on this target")
#endif
