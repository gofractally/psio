// Must not compile, one case to a define; without a define it compiles.
//
// The text of a section declaration (what PSIO_WASM_SECTION hands the
// compiler on a wasm target) for a name that cannot be used. Each is a
// compile error that names the reason.

#include <psio/wasm_section.hpp>

#include <array>

inline constexpr std::array<char, 2> bytes{'o', 'k'};

// the control
inline constexpr auto good = psio::wasm_section::assembler_text("psio.test", bytes);
static_assert(good.size() > bytes.size());

#ifdef WS_FAIL_NAME_WITH_A_SPACE
inline constexpr auto bad = psio::wasm_section::assembler_text("two words", bytes);
#endif

// A name the toolchain owns: the linker reads a section called
// "producers" as its own, and fails on these bytes.
#ifdef WS_FAIL_NAME_OF_THE_TOOLCHAIN
inline constexpr auto bad = psio::wasm_section::assembler_text("producers", bytes);
#endif

#ifdef WS_FAIL_RELOC_NAME
inline constexpr auto bad = psio::wasm_section::assembler_text("reloc.CODE", bytes);
#endif

// The text is made by the compiler, for the compiler: it is not a function
// a program can call when it runs.
#ifdef WS_FAIL_TEXT_AT_RUN_TIME
auto text_at_run_time(const std::array<char, 2>& contents)
{
   return psio::wasm_section::assembler_text("psio.test", contents);
}
#endif
