// Must not compile, one case to a define; without a define it compiles.
//
// The text of a section declaration (what PSIO_WASM_SECTION hands the
// compiler on a wasm target) for a name that cannot be used, and the
// declaration itself in a place it cannot be. Each is a compile error that
// names the reason.

#include <psio/wasm_section.hpp>

#include <array>

inline constexpr std::array<char, 2> bytes{'o', 'k'};

// the control
inline constexpr auto good = psio::wasm_section::assembler_text("psio.test", bytes);
static_assert(good.size() > bytes.size());

// the declaration where it belongs: at namespace scope, in any namespace
PSIO_WASM_SECTION("psio.test", bytes);
namespace test_named
{
   PSIO_WASM_SECTION("psio.test", bytes);
}
namespace
{
   PSIO_WASM_SECTION("psio.test", bytes);
}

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

// The declaration inside a function or a class. On a wasm target the one
// in a function is an asm statement, whose section lines cut the
// function's code: the module links and does not validate. It must not
// compile, and on every target: a build for the host must not pass what a
// build for wasm refuses.
#ifdef WS_FAIL_IN_A_FUNCTION
int in_a_function()
{
   PSIO_WASM_SECTION("psio.test", bytes);
   return 1;
}
#endif

#ifdef WS_FAIL_IN_A_CLASS
struct in_a_class
{
   PSIO_WASM_SECTION("psio.test", bytes);
};
#endif

// The text is made by the compiler, for the compiler: it is not a function
// a program can call when it runs.
#ifdef WS_FAIL_TEXT_AT_RUN_TIME
auto text_at_run_time(const std::array<char, 2>& contents)
{
   return psio::wasm_section::assembler_text("psio.test", contents);
}
#endif
