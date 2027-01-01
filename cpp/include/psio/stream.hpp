#pragma once
//
// psio/stream.hpp — shared sink primitives used by every binary format.
//
// Every encoder walks its shape once and writes bytes into a sink. The
// sink concept is uniform across walks so the *same* walker routine
// can drive:
//
//   - `size_stream`      — just counts bytes (the packsize pass)
//   - `fast_buf_stream`  — raw-cursor write into a pre-sized buffer
//                          (after packsize sized it)
//   - `fixed_buf_stream` — raw-cursor write with per-call bounds check
//                          (when packsize was skipped or untrusted)
//   - `vector_stream`    — grow a std::vector as you write
//   - `string_stream`    — grow a std::string as you write (JSON path)
//
// The shared surface is small:
//
//   s.write(char)                   — single byte
//   s.write(const void*, size_t)    — raw bytes
//   s.put(const T&)                 — sizeof(T) raw bytes of T
//   s.write_raw(const T&)           — alias of put, kept for v1 parity
//   s.rewrite(size_t, const void*, size_t)
//   s.rewrite_raw(size_t, const T&) — patch an earlier offset
//   s.skip(int32_t)                 — advance without writing
//   s.about_to_write(size_t)        — optional reserve hint
//   s.written() const               — bytes emitted so far
//
// The `put` method is a psio addition for clarity at call sites —
// `s.put(len)` reads better than `s.write_raw(len)`; both compile to
// the same thing.
//
// These types are direct ports of v1's `psio/stream.hpp`. See the
// v1 header for the long history of tuning that went into them.

#include <psio/error.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace psio {

   namespace detail
   {
      // Reached in a constant expression by a write of a type whose bytes
      // cannot be told there: not constexpr, so the compiler names it.
      // (Defined, as every function that is named must be. The code that
      // names it is compiled for run time too, where nothing reaches it.)
      [[noreturn]] inline void not_writable_in_a_constant_expression() { std::abort(); }

      // The `n` object-representation bytes of the elements at `src`, for a
      // constant expression: there a pointer cannot be read as bytes, so
      // each element is written from its value, in the byte order of the
      // platform (`order`): low byte first or high byte first. Those are
      // the bytes memcpy copies at run time, whichever the platform is.
      // Integers and enums of up to 64 bits, bool, the character types,
      // std::byte, float and double; any other type, or a platform whose
      // byte order is neither, is not a constant expression.
      template <typename U>
      constexpr void constant_bytes(char* out, const U* src, std::size_t n,
                                    std::endian order = std::endian::native)
      {
         if constexpr (std::is_integral_v<U> || std::is_enum_v<U>)
         {
            if (sizeof(U) > sizeof(std::uint64_t) || n % sizeof(U) != 0 ||
                (order != std::endian::little && order != std::endian::big))
               not_writable_in_a_constant_expression();
            for (std::size_t i = 0; i < n / sizeof(U); ++i)
            {
               auto bits = static_cast<std::uint64_t>(src[i]);
               for (std::size_t b = 0; b < sizeof(U); ++b)
               {
                  const std::size_t at = order == std::endian::little ? b : sizeof(U) - 1 - b;
                  out[i * sizeof(U) + at] =
                     static_cast<char>(static_cast<unsigned char>(bits & 0xff));
                  bits >>= 8;
               }
            }
         }
         else if constexpr (std::is_same_v<U, float> || std::is_same_v<U, double>)
         {
            // each element as the integer that has its bits
            using Bits = std::conditional_t<std::is_same_v<U, float>, std::uint32_t, std::uint64_t>;
            static_assert(sizeof(Bits) == sizeof(U));
            if (n % sizeof(U) != 0)
               not_writable_in_a_constant_expression();
            for (std::size_t i = 0; i < n / sizeof(U); ++i)
            {
               const auto bits = __builtin_bit_cast(Bits, src[i]);
               constant_bytes(out + i * sizeof(U), &bits, sizeof(U), order);
            }
         }
         else
            not_writable_in_a_constant_expression();
      }
   }  // namespace detail

   // ── Bitwise-serialization trait ─────────────────────────────────────────
   //
   // Types that are memcpy-safe on the wire — used by the vector bulk
   // write fast path. Arithmetic + enum types qualify automatically.
   // User types opt in via `psio::is_bitwise_copy<T>` specialization.

   template <typename T>
   struct is_bitwise_copy : std::false_type
   {
   };

   template <typename T>
   constexpr bool has_bitwise_serialization();

   namespace detail {
      template <typename T>
      struct is_std_array_of_bitwise : std::false_type
      {
      };
      template <typename U, std::size_t N>
      struct is_std_array_of_bitwise<std::array<U, N>>
         : std::bool_constant<has_bitwise_serialization<U>() &&
                              sizeof(std::array<U, N>) == N * sizeof(U)>
      {
      };
   }  // namespace detail

   template <typename T>
   constexpr bool has_bitwise_serialization()
   {
      if constexpr (std::is_arithmetic_v<T>)
         return true;
      else if constexpr (std::is_enum_v<T>)
      {
         static_assert(!std::is_convertible_v<T, std::underlying_type_t<T>>,
                       "serializing unscoped enum");
         return true;
      }
      else if constexpr (is_bitwise_copy<T>::value)
         return true;
      else if constexpr (detail::is_std_array_of_bitwise<T>::value)
         return true;
      else
         return false;
   }

   // ── size_stream ─────────────────────────────────────────────────────────
   //
   // Zero-overhead packsize counter. Every write op is a `size += n`
   // arithmetic update — compiler inlines it to a running total.

   struct size_stream
   {
      std::size_t size = 0;

      void about_to_write(std::size_t) noexcept {}

      void write(char) noexcept { ++size; }
      void write(const void*, std::size_t n) noexcept { size += n; }

      void rewrite(std::size_t, const void*, std::size_t) noexcept {}

      template <typename T>
      void put(const T&) noexcept
      {
         size += sizeof(T);
      }
      template <typename T>
      void write_raw(const T& v) noexcept
      {
         put(v);
      }
      template <typename T>
      void rewrite_raw(std::size_t, const T&) noexcept
      {
      }

      void        skip(std::int32_t s) noexcept { size += s; }
      std::size_t written() const noexcept { return size; }
   };

   // ── fixed_buf_stream — bounds-checked raw cursor ────────────────────────
   //
   // Use when the caller cannot prove the buffer is big enough — every
   // write checks the remaining capacity. Overrun throws `codec_exception`
   // with native exception support, or aborts when exceptions are disabled.
   // Untrusted codec input should use validate()'s status API before writing.

   struct fixed_buf_stream
   {
      static inline char empty_storage{};
      char* begin;
      char* pos;
      char* end;

      fixed_buf_stream(char* p, std::size_t size) noexcept
         : begin(p ? p : &empty_storage), pos(begin), end(begin + size)
      {
      }

      void about_to_write(std::size_t) noexcept {}

      void write(char ch)
      {
         if (pos >= end)
            overrun();
         *pos++ = ch;
      }

      void write(const void* src, std::size_t n)
      {
         if (n > remaining())
            overrun();
         if (n == 0) return;
         std::memcpy(pos, src, n);
         pos += n;
      }

      void rewrite(std::size_t offset, const void* src, std::size_t n)
      {
         const auto capacity = static_cast<std::size_t>(end - begin);
         if (offset > capacity || n > capacity - offset)
            overrun();
         if (n == 0) return;
         std::memcpy(begin + offset, src, n);
      }

      template <typename T>
      void put(const T& v)
      {
         write(&v, sizeof(T));
      }
      template <typename T>
      void write_raw(const T& v)
      {
         put(v);
      }
      template <typename T>
      void rewrite_raw(std::size_t offset, const T& v)
      {
         rewrite(offset, &v, sizeof(T));
      }

      void skip(std::int32_t s)
      {
         if ((s >= 0 && static_cast<std::uint32_t>(s) > remaining()) ||
             (s < 0 && static_cast<std::size_t>(-static_cast<std::int64_t>(s)) > consumed()))
            overrun();
         pos += s;
      }

      std::size_t remaining() const noexcept { return end - pos; }
      std::size_t consumed() const noexcept { return pos - begin; }
      std::size_t written() const noexcept { return pos - begin; }

     private:
      [[noreturn]] static void overrun()
      {
#if defined(__cpp_exceptions) && defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
         throw codec_exception{
            codec_error{"stream overrun", 0, "fixed_buf_stream"}};
#else
         ::psio::codec_abort_without_exceptions(
            codec_error{"stream overrun", 0, "fixed_buf_stream"});
#endif
      }
   };

   // ── fast_buf_stream — un-checked raw cursor ─────────────────────────────
   //
   // Assumes packsize has already proved the buffer is exactly the
   // right size. No bounds checks — every write is a bare memcpy plus
   // pointer advance. This is the hot path for encode.

   struct fast_buf_stream
   {
      char* begin;
      char* pos;
      char* end;

      constexpr fast_buf_stream(char* p, std::size_t size) noexcept
         : begin(p), pos(p), end(p + size)
      {
      }

      constexpr void about_to_write(std::size_t) noexcept {}

      constexpr void write(char ch) noexcept { *pos++ = ch; }

      void write(const void* src, std::size_t n) noexcept
      {
         if (n == 0) return;
         std::memcpy(pos, src, n);
         pos += n;
      }

      // The same bytes from a pointer whose type is known: at run time the
      // copy above; in a constant expression, where an object cannot be
      // read as bytes, the bytes of each element (detail::constant_bytes).
      template <typename U>
         requires(!std::is_void_v<U>)
      constexpr void write(const U* src, std::size_t n) noexcept
      {
         if (n == 0) return;
         if consteval
         {
            detail::constant_bytes(pos, src, n);
         }
         else
         {
            std::memcpy(pos, src, n);
         }
         pos += n;
      }

      void rewrite(std::size_t offset, const void* src, std::size_t n) noexcept
      {
         if (n == 0) return;
         std::memcpy(begin + offset, src, n);
      }

      template <typename U>
         requires(!std::is_void_v<U>)
      constexpr void rewrite(std::size_t offset, const U* src, std::size_t n) noexcept
      {
         if (n == 0) return;
         if consteval
         {
            detail::constant_bytes(begin + offset, src, n);
         }
         else
         {
            std::memcpy(begin + offset, src, n);
         }
      }

      template <typename T>
      void put(const T& v) noexcept
      {
         std::memcpy(pos, &v, sizeof(T));
         pos += sizeof(T);
      }
      template <typename T>
      void write_raw(const T& v) noexcept
      {
         put(v);
      }
      template <typename T>
      void rewrite_raw(std::size_t offset, const T& v) noexcept
      {
         std::memcpy(begin + offset, &v, sizeof(T));
      }

      constexpr void skip(std::int32_t s) noexcept { pos += s; }

      constexpr std::size_t remaining() const noexcept { return end - pos; }
      constexpr std::size_t consumed() const noexcept { return pos - begin; }
      constexpr std::size_t written() const noexcept { return pos - begin; }
   };

   // ── vector_stream — grow-into-vector ────────────────────────────────────

   struct vector_stream
   {
      std::vector<char>& data;

      explicit vector_stream(std::vector<char>& d) noexcept : data(d) {}

      void about_to_write(std::size_t amount)
      {
         data.reserve(data.size() + amount);
      }

      void write(char ch) { data.push_back(ch); }

      void write(const void* src, std::size_t n)
      {
         // Not insert(end(), ...): GCC warns (-Wnonnull) about the elements
         // it would move up, of which there are none at the end.
         if (n == 0) return;
         const std::size_t at = data.size();
         data.resize(at + n);
         std::memcpy(data.data() + at, src, n);
      }

      void rewrite(std::size_t offset, const void* src, std::size_t n)
      {
         std::memcpy(data.data() + offset, src, n);
      }

      template <typename T>
      void put(const T& v)
      {
         write(&v, sizeof(T));
      }
      template <typename T>
      void write_raw(const T& v)
      {
         put(v);
      }
      template <typename T>
      void rewrite_raw(std::size_t offset, const T& v)
      {
         rewrite(offset, &v, sizeof(T));
      }

      // Reserve `n` bytes at the current end. The bytes are
      // value-initialized (zero) so callers can subsequently
      // `rewrite()` over them or leave them as zero placeholders.
      void skip(std::int32_t n) { data.resize(data.size() + n); }

      std::size_t written() const noexcept { return data.size(); }
   };

   // ── string_stream — grow-into-string (JSON path) ────────────────────────

   struct string_stream
   {
      std::string& data;

      explicit string_stream(std::string& d) noexcept : data(d) {}

      void about_to_write(std::size_t amount) { data.reserve(data.size() + amount); }

      void write(char ch) { data.push_back(ch); }

      void write(const void* src, std::size_t n)
      {
         const char* s = static_cast<const char*>(src);
         data.insert(data.end(), s, s + n);
      }

      void rewrite(std::size_t offset, const void* src, std::size_t n)
      {
         std::memcpy(data.data() + offset, src, n);
      }

      template <typename T>
      void put(const T& v)
      {
         write(&v, sizeof(T));
      }
      template <typename T>
      void write_raw(const T& v)
      {
         put(v);
      }
      template <typename T>
      void rewrite_raw(std::size_t offset, const T& v)
      {
         rewrite(offset, &v, sizeof(T));
      }

      // Reserve `n` zero bytes at the end, as vector_stream::skip does.
      void skip(std::int32_t n) { data.resize(data.size() + n); }

      std::size_t written() const noexcept { return data.size(); }
   };

   // A sink in the sense of this header: what a format's `to_F(v, sink)`
   // accepts besides its natural buffer.
   template <typename S>
   concept stream_sink = requires(S& s, const void* p, std::size_t n, std::int32_t k) {
      s.write(p, n);
      s.rewrite(n, p, n);
      s.skip(k);
      { s.written() } -> std::convertible_to<std::size_t>;
   };

   // ── input_stream — a read cursor over borrowed bytes ────────────────────
   //
   // The counterpart of the sinks above for code that parses a byte format
   // by hand, one field after another: a position that advances, bounds
   // checked on every read. Reading past the end fails through
   // psio::codec_abort ("stream overrun"): a codec_exception where
   // exceptions are enabled, the abort handler and std::abort otherwise.
   // Code that must not fail tests `remaining()` first.
   //
   //    psio::input_stream in{bytes};
   //    auto magic   = in.get<std::uint32_t>();        // raw little-endian host bytes
   //    auto count   = psio::varuint32_from_bin(in);   // psio/bin.hpp
   //    auto payload = in.read_bytes(count);           // borrowed, not copied
   //    auto record  = psio::from_bin<Header>(in);     // one bin value, cursor advanced
   //    in.position();  in.remaining();
   //
   // The typed and varint readers live with their format (psio/bin.hpp).
   struct input_stream
   {
      const char* begin = nullptr;
      const char* pos   = nullptr;
      const char* end   = nullptr;

      constexpr input_stream() noexcept = default;
      constexpr input_stream(const char* p, std::size_t size) noexcept
         : begin(p), pos(p), end(p + size)
      {
      }
      constexpr input_stream(std::span<const char> bytes) noexcept
         : input_stream(bytes.data(), bytes.size())
      {
      }
      constexpr input_stream(std::string_view text) noexcept
         : input_stream(text.data(), text.size())
      {
      }
      input_stream(const std::vector<char>& bytes) noexcept
         : input_stream(bytes.data(), bytes.size())
      {
      }

      // Bytes consumed so far / still to read.
      [[nodiscard]] constexpr std::size_t position() const noexcept
      {
         return static_cast<std::size_t>(pos - begin);
      }
      [[nodiscard]] constexpr std::size_t remaining() const noexcept
      {
         return static_cast<std::size_t>(end - pos);
      }
      [[nodiscard]] constexpr bool empty() const noexcept { return pos == end; }
      // What is left, without consuming it.
      [[nodiscard]] constexpr std::span<const char> rest() const noexcept
      {
         return std::span<const char>{pos, remaining()};
      }
      constexpr operator std::span<const char>() const noexcept { return rest(); }

      void check_available(std::size_t size) const
      {
         if (size > remaining())
            overrun();
      }
      void read(void* dest, std::size_t size)
      {
         check_available(size);
         if (size)
            std::memcpy(dest, pos, size);
         pos += size;
      }
      // sizeof(T) raw bytes into `dest` (host byte order).
      template <typename T>
         requires std::is_trivially_copyable_v<T>
      void read_raw(T& dest)
      {
         read(&dest, sizeof(T));
      }
      template <typename T>
         requires std::is_trivially_copyable_v<T>
      [[nodiscard]] T get()
      {
         T value;
         read(&value, sizeof(T));
         return value;
      }
      // The next `size` bytes, borrowed from the input.
      [[nodiscard]] std::span<const char> read_bytes(std::size_t size)
      {
         check_available(size);
         const std::span<const char> out{pos, size};
         pos += size;
         return out;
      }
      void skip(std::size_t size)
      {
         check_available(size);
         pos += size;
      }

      [[noreturn]] static void overrun()
      {
         ::psio::codec_abort(codec_error{"stream overrun", 0, "input_stream"});
      }
   };

   // ── Small on-stack buffer ───────────────────────────────────────────────
   //
   // Used by narrow fast paths that build up a few bytes then emit
   // (varint encoders, etc.). Not a stream per se — direct access to
   // `data` and `pos`.

   template <int MaxSize>
   struct small_buffer
   {
      char  data[MaxSize];
      char* pos{data};

      void reverse() noexcept { std::reverse(data, pos); }
   };

}  // namespace psio
