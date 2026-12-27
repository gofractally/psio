// Must not compile, one case to a define; without a define it compiles.
//
// The names for a constant expression (psio::ConstexprSchemaBuilder,
// psio::to_pssz_constexpr) given a type that is not reflected where they
// are named, or an enum whose names are given further down. Each is a
// compile error that names the type. None may build a schema of an
// "unknown" type, leave an enum's names out, or pack other bytes.

#include <psio/schema_constexpr.hpp>

#include <psio/reflect.hpp>
#include <psio/wit_resource.hpp>

#include <cstddef>
#include <cstdint>
#include <variant>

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

// An enum without names is a shape of a schema (its integer), and so is one
// whose names are given above the builder (an Enum that holds them).
enum class Plain : std::uint8_t
{
   one = 1
};
enum class Named : std::uint8_t
{
   first  = 1,
   second = 2
};
PSIO_REFLECT_ENUM(Named, first, second)
struct Enums
{
   Plain p{};
   Named n{};
};
PSIO_REFLECT(Enums, p, n)

static_assert(
   []
   {
      const psio::Schema schema = psio::ConstexprSchemaBuilder{}.insert<Enums>("enums").build();
      std::size_t        enums = 0, names = 0;
      for (const auto& type : schema.types)
         if (const auto* e = std::get_if<psio::schema_types::Enum>(&type.type->value))
         {
            ++enums;
            names += e->members.size();
         }
      return enums == 1 && names == 2;
   }());

// A resource that is reflected above the builder is a Resource of the
// schema, under the name its PSIO_REFLECT gives it.
struct KnownHandle : psio::wit_resource
{
   std::uint32_t id = 0;
};
PSIO_REFLECT(KnownHandle, id)

static_assert(
   []
   {
      const psio::Schema schema =
         psio::ConstexprSchemaBuilder{}.insert<KnownHandle>("handle").build();
      std::size_t resources = 0, named = 0;
      for (const auto& type : schema.types)
         if (const auto* r = std::get_if<psio::schema_types::Resource>(&type.type->value))
         {
            ++resources;
            named += r->name == "KnownHandle";
         }
      return resources == 1 && named == 1;
   }());

// ─── A type that is not reflected at all ─────────────────────────────

#ifdef SCX_FAIL_NOT_REFLECTED
struct Stranger
{
   std::uint32_t a = 7;
};
static_assert(psio::ConstexprSchemaBuilder{}.insert<Stranger>("stranger").build().types.size() ==
              2);
#endif

// a resource: its name in the schema is the one PSIO_REFLECT gives it
#ifdef SCX_FAIL_RESOURCE_NOT_REFLECTED
struct StrangerHandle : psio::wit_resource
{
   std::uint32_t id = 0;
};
static_assert(
   psio::ConstexprSchemaBuilder{}.insert<StrangerHandle>("handle").build().types.size() == 2);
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

#ifdef SCX_FAIL_RESOURCE_BEFORE_REFLECT
struct EarlyHandle : psio::wit_resource
{
   std::uint32_t id = 0;

   static constexpr std::size_t types()
   {
      return psio::ConstexprSchemaBuilder{}.insert<EarlyHandle>("handle").build().types.size();
   }
};
PSIO_REFLECT(EarlyHandle, id)
#endif

#ifdef SCX_FAIL_PACK_BEFORE_REFLECT
struct EarlyPack
{
   std::uint32_t a = 7;

   constexpr std::size_t packed() const { return psio::to_pssz_constexpr(*this).size(); }
};
PSIO_REFLECT(EarlyPack, a)
#endif

// ─── An enum whose names are given below the place it is named ───────
//
// Without its PSIO_REFLECT_ENUM an enum is its integer, which is a schema
// too: the builder cannot tell, where it runs, that the names follow. The
// compiler must refuse the file all the same, and name the enum: its names
// would be missing from the constant, and from every later use in the
// file, with nothing said.

// a schema constant named above the PSIO_REFLECT_ENUM of an enum it holds
#ifdef SCX_FAIL_ENUM_BELOW_CONSTANT
enum class Late : std::uint8_t
{
   first  = 1,
   second = 2
};
struct HoldsLate
{
   Late          k{};
   std::uint32_t n = 0;
};
PSIO_REFLECT(HoldsLate, k, n)
struct late_api
{
   static HoldsLate get(std::uint32_t id);
};
PSIO_INTERFACE(late_api, types(HoldsLate), funcs(func(get, id)))
static constexpr auto& late_schema = psio::interface_schema_constant<late_api>;
PSIO_REFLECT_ENUM(Late, first, second)
#endif

// the builder named in a function that is never called, between an enum
// and its PSIO_REFLECT_ENUM (a compiler that instantiates it there)
#ifdef SCX_FAIL_ENUM_BELOW_BUILDER
enum class LateColor : std::uint8_t
{
   red   = 1,
   green = 2
};
struct NamesLateColor
{
   static constexpr std::size_t types()
   {
      return psio::ConstexprSchemaBuilder{}.insert<LateColor>("color").build().types.size();
   }
};
PSIO_REFLECT_ENUM(LateColor, red, green)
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
