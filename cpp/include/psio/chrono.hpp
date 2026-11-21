#pragma once

#include <psio/reflect.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <type_traits>

namespace psio::detail
{
   // Standard chrono values carry their Rep count on the wire. Period and
   // clock are properties of the C++ type; no object representation is copied.
   // Keep this a type projection: the existing format codecs own every byte.
   template <typename T>
   struct chrono_projection
   {
      static constexpr bool is_chrono = false;
      static constexpr bool enabled = false;
   };

   template <typename Rep, typename Period>
   struct chrono_projection<std::chrono::duration<Rep, Period>>
   {
      using type = std::chrono::duration<Rep, Period>;
      using rep = Rep;
      static constexpr bool is_chrono = true;
      static constexpr bool enabled = std::is_integral_v<Rep> &&
         !std::is_same_v<Rep, bool> && sizeof(Rep) <= 8;
      static constexpr Rep count(const type& value) noexcept { return value.count(); }
      static constexpr type make(Rep value) noexcept { return type{value}; }
   };

   template <typename Clock, typename Duration>
   struct chrono_projection<std::chrono::time_point<Clock, Duration>>
   {
      using type = std::chrono::time_point<Clock, Duration>;
      using rep = typename Duration::rep;
      static constexpr bool is_chrono = true;
      static constexpr bool enabled = chrono_projection<Duration>::enabled;
      static constexpr rep count(const type& value) noexcept
      { return value.time_since_epoch().count(); }
      static constexpr type make(rep value) noexcept { return type{Duration{value}}; }
   };

   template <typename T>
   using chrono_projection_t = chrono_projection<std::remove_cvref_t<T>>;
   template <typename T>
   inline constexpr bool chrono_enabled_v =
      chrono_projection<std::remove_cvref_t<T>>::enabled;
   template <typename T>
   using chrono_rep_t = typename chrono_projection<std::remove_cvref_t<T>>::rep;

   template <typename T>
   struct chrono_array
   {
      static constexpr bool enabled = false;
   };
   template <typename T, std::size_t N>
   struct chrono_array<std::array<T, N>>
   {
      static constexpr bool enabled = true;
      static constexpr std::size_t size = N;
      using element = T;
   };

   // A matching sizeof does not prove chrono's representation is its Rep.
   // Exclude only affected record/array optimizations; all other fast paths
   // keep their previous eligibility.
   template <typename T>
   consteval bool contains_chrono_storage()
   {
      using U = std::remove_cvref_t<T>;
      if constexpr (chrono_projection<U>::is_chrono)
         return true;
      else if constexpr (chrono_array<U>::enabled)
      {
         if constexpr (chrono_array<U>::size == 0) return false;
         else return contains_chrono_storage<typename chrono_array<U>::element>();
      }
      else if constexpr (::psio::Reflected<U>)
         return []<std::size_t... I>(std::index_sequence<I...>) {
            return (contains_chrono_storage<
               typename ::psio::reflect<U>::template member_type<I>>() || ...);
         }(std::make_index_sequence<::psio::reflect<U>::member_count>{});
      else return false;
   }
   template <typename T>
   inline constexpr bool contains_chrono_storage_v = contains_chrono_storage<T>();
}
