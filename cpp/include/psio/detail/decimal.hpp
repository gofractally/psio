#pragma once
//
// psio/detail/decimal.hpp — the decimal text of an integer.
//
// What std::to_string gives for an integer, usable in a constant
// expression (std::to_string is not one before C++26): the schema builder
// writes `@N` type names, positional parameter names and attribute values
// with it, and a schema is built in a constant expression when it is
// carried in a wasm section (schema_constexpr.hpp).

#include <concepts>
#include <cstddef>
#include <string>
#include <type_traits>

namespace psio::detail
{
   template <std::integral I>
   constexpr std::string decimal(I value)
   {
      using U = std::make_unsigned_t<I>;
      char        digits[24];
      std::size_t n        = 0;
      const bool  negative = std::is_signed_v<I> && value < 0;
      // The magnitude, without overflow for the most negative value.
      U magnitude = negative ? static_cast<U>(U{0} - static_cast<U>(value))
                             : static_cast<U>(value);
      do
      {
         digits[n++] = static_cast<char>('0' + magnitude % 10);
         magnitude /= 10;
      } while (magnitude != 0);
      std::string out;
      if (negative)
         out.push_back('-');
      while (n != 0)
         out.push_back(digits[--n]);
      return out;
   }
}  // namespace psio::detail
