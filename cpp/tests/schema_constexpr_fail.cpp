// Must not compile, one case to a define; without a define it compiles.
//
// The names for a constant expression (psio::ConstexprSchemaBuilder,
// psio::to_pssz_constexpr) given a type that is not reflected where they
// are named. Each is a compile error that names the type. None may build a
// schema of an "unknown" type or pack other bytes.

#include <psio/schema_constexpr.hpp>

#include <psio/reflect.hpp>

#include <cstddef>
#include <cstdint>

// ─── The control: a reflected record, through both names ─────────────

struct Known
{
   std::uint32_t a = 7;
};
PSIO_REFLECT(Known, a)

// the record, its member's type, the name it was given
static_assert(psio::ConstexprSchemaBuilder{}.insert<Known>("known").build().types.size() == 3);
// one byte for the size of the fixed part, then a
static_assert(psio::to_pssz_constexpr(Known{}).size() == 5);

// ─── A type that is not reflected at all ─────────────────────────────

#ifdef SCX_FAIL_NOT_REFLECTED
struct Stranger
{
   std::uint32_t a = 7;
};
static_assert(psio::ConstexprSchemaBuilder{}.insert<Stranger>("stranger").build().types.size() ==
              2);
#endif

// ─── A record named in its own function, before its PSIO_REFLECT ─────
//
// The functions are never called. A compiler that instantiates a constexpr
// function template where it is first named (clang) must refuse them
// there: what it instantiated for the record would otherwise be used, as
// it is, by every later use in the file.

#ifdef SCX_FAIL_SCHEMA_BEFORE_REFLECT
struct EarlySchema
{
   std::uint32_t a = 7;

   static constexpr std::size_t types()
   {
      return psio::ConstexprSchemaBuilder{}.insert<EarlySchema>("early").build().types.size();
   }
};
PSIO_REFLECT(EarlySchema, a)
#endif

#ifdef SCX_FAIL_PACK_BEFORE_REFLECT
struct EarlyPack
{
   std::uint32_t a = 7;

   constexpr std::size_t packed() const { return psio::to_pssz_constexpr(*this).size(); }
};
PSIO_REFLECT(EarlyPack, a)
#endif

// ─── The class of the rules, as the run-time builder holds it ────────
//
// BasicSchemaBuilder<false> is what psio::SchemaBuilder runs, where an
// unknown type is written as one. It is not a name for a constant
// expression, and one that reaches an unknown type through it is refused.

#ifdef SCX_FAIL_UNKNOWN_IN_CONSTANT
struct Unlisted
{
   std::uint32_t a = 7;
};
static_assert(
   psio::schema_types::BasicSchemaBuilder<false>{}.insert<Unlisted>("unlisted").build().types.size() ==
   2);
#endif
