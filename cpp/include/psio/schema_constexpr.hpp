#pragma once
//
// psio/schema_constexpr.hpp — a schema as a compile-time constant.
//
// The Schema IR of an interface is built by psio::SchemaBuilder
// (schema_builder.hpp) and packed by psio::to_pssz (pssz.hpp). The code of
// both runs in a constant expression too, under the names
// psio::ConstexprSchemaBuilder and psio::to_pssz_constexpr, so the packed
// schema of a program's interface can be a constant of the program: made
// when the program is compiled, by the code that makes it at run time.
// There is one writer. Nothing in this header walks a type or writes a
// byte of a schema.
//
//    constexpr auto& bytes = psio::interface_schema_constant<my_api>;
//    // std::array<char, N>, the bytes of
//    // psio::to_pssz(psio::SchemaBuilder{}.insert_interface<my_api>().build())
//
// To carry such a constant in a wasm module outside linear memory, see
// psio/wasm_section.hpp.
//
// Any bytes a constant expression makes become an array the same way. A
// schema that is more than one interface (a record with the Schema among
// its members, say) is a maker of its own:
//
//    struct my_schema
//    {
//       static constexpr std::vector<char> make()
//       {
//          return psio::to_pssz_constexpr(/* a value */);
//       }
//    };
//    psio::constant_bytes<my_schema>      // std::array<char, N>
//
// The two names for a constant expression are named where the types are
// reflected already: below their PSIO_REFLECT and PSIO_REFLECT_ENUM, not
// in a member function of a record that is reflected below it
// (schema_builder.hpp "The builder", pssz.hpp psio::to_pssz_constexpr say
// why). A record that is not reflected where the builder is instantiated
// for it is a compile error that names it. So is an enum whose
// PSIO_REFLECT_ENUM comes further down the file than that: the schema
// would hold it as its integer, without its names. (An enum with no
// PSIO_REFLECT_ENUM in the file is its integer, as at run time.)
//
// Where the builder is instantiated is the compiler's choice, so which
// compiler refuses a type named too early depends on how it was named:
//   - A schema constant (interface_schema_constant, constant_bytes), or
//     any constant made with the builder, is made where it is named.
//     Above the reflection of a type it holds it is refused by clang and
//     by GCC.
//   - The builder named in a function above the reflection, with no
//     constant made of it there, is instantiated there by clang, which
//     refuses it. GCC instantiates it when the file has been read to its
//     end: it finds the reflection and writes the record's members and
//     the enum's names. No error, and the right schema.
// Neither writes other bytes.
//
// The maker is evaluated once: its bytes are held in a buffer of fixed
// capacity (constant_capacity) and the array of their exact size is cut
// from that, because the size of an array must be known before the bytes
// are made, and making them twice costs twice the compile time.
//
// Compilers. The constant has been made with clang 21 and 22, Apple clang
// 17 and GCC 15, and is the run-time writer's bytes with each. (Placing it
// in a wasm section is clang's alone: wasm_section.hpp.)
//
// Limits. Each is a compile error that names its cause, never other bytes:
//
//   - What the writer cannot do in a constant expression: the `default`
//     attribute of a float member whose initialiser is not zero
//     (std::to_chars); a record with a scalar member whose default
//     construction is not a constant expression (the builder reads the
//     member's initialiser from a default-constructed record: one that
//     holds a std::map, say, or a schema_types::Box by value); a naming
//     error (SchemaBuilder::status()).
//   - More than constant_capacity bytes
//     (constant_bytes_exceed_constant_capacity). Under clang only a build
//     that has raised -fconstexpr-steps meets that error: with the limit
//     as it is unless given, clang's own limits are met first (next).
//   - The compiler's own limits on one constant expression.
//     clang counts steps (-fconstexpr-steps=, 1048576 unless given) and
//     refuses an array of more elements than that number. With clang 22
//     making a packed schema takes about 185 steps a byte: some 390
//     thousand for the 2117 bytes of the first schema of this header's
//     test. (Counted with the limit lowered on a static_assert of
//     interface_schema_bytes<Tag>().size(), the bytes without the buffer
//     they are held in.) So the limit as it is unless given is enough for
//     a schema of a few kilobytes, and a larger one needs it raised; so do
//     bytes near constant_capacity, whatever makes them. It cannot be
//     lowered: the buffer has constant_capacity elements. clang also
//     limits call depth (-fconstexpr-depth=, 512 unless given), which a
//     type nested very deep would meet; lists nested twenty deep do not.
//     GCC counts operations (-fconstexpr-ops-limit=, 33554432 unless
//     given) and the turns of one loop (-fconstexpr-loop-limit=, 262144
//     unless given). With GCC 15 the same schema takes between 3.5 and 4
//     million operations, so the limits as they are unless given are
//     enough for a schema several times its size. A constant of more than
//     262144 bytes needs both raised, whatever makes it; with both raised
//     GCC meets the capacity error at one byte over constant_capacity.

#include <psio/pssz.hpp>
#include <psio/schema_builder.hpp>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <vector>

namespace psio
{
   // The packed Schema IR of the interface `Tag` (PSIO_INTERFACE): what the
   // builder builds for it, as PSSZ, for a constant expression. At run time
   // the same bytes are
   // psio::to_pssz(psio::SchemaBuilder{}.insert_interface<Tag>().build()).
   template <typename Tag>
   [[nodiscard]] constexpr std::vector<char> interface_schema_bytes()
   {
      return to_pssz_constexpr(
         ConstexprSchemaBuilder{}.template insert_interface<Tag>().build());
   }

   // The most bytes one constant may hold.
   inline constexpr std::size_t constant_capacity = std::size_t{1} << 20;

   namespace detail
   {
      // Reached in a constant expression by bytes that do not fit
      // constant_capacity: not constexpr, so the compiler names it.
      // (Defined, as every function that is named must be; the function
      // that names it runs in the compiler only.)
      [[noreturn]] inline void constant_bytes_exceed_constant_capacity() { std::abort(); }

      struct held_bytes
      {
         std::array<char, constant_capacity> data{};
         std::size_t                         size = 0;
      };

      template <typename Bytes>
      consteval held_bytes hold_bytes(const Bytes& bytes)
      {
         held_bytes held;
         if (bytes.size() > constant_capacity)
            constant_bytes_exceed_constant_capacity();
         for (std::size_t i = 0; i < bytes.size(); ++i)
            held.data[i] = bytes[i];
         held.size = bytes.size();
         return held;
      }

      template <typename Maker>
      struct constant_storage
      {
         // The one evaluation of the maker.
         static constexpr held_bytes held = hold_bytes(Maker::make());
         // Its bytes, in an array of their size.
         static constexpr std::array<char, held.size> value = [] {
            std::array<char, held.size> out{};
            for (std::size_t i = 0; i < held.size; ++i)
               out[i] = held.data[i];
            return out;
         }();
      };

      template <typename Tag>
      struct interface_schema_maker
      {
         static constexpr std::vector<char> make() { return interface_schema_bytes<Tag>(); }
      };
   }  // namespace detail

   // The bytes `Maker::make()` returns in a constant expression, as a
   // std::array<char, N> of exactly their size.
   template <typename Maker>
   inline constexpr const auto& constant_bytes = detail::constant_storage<Maker>::value;

   // interface_schema_bytes<Tag>() as a constant: std::array<char, N>.
   template <typename Tag>
   inline constexpr const auto& interface_schema_constant =
      constant_bytes<detail::interface_schema_maker<Tag>>;
}  // namespace psio
