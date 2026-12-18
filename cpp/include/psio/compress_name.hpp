#pragma once
/*
The MIT License (MIT)

Copyright (c) 2014 Mark Thomas Nelson

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

 This code was derived from code written to illustrate the article:
 Data Compression With Arithmetic Coding
 by Mark Nelson
 published at:
https://marknelson.us/posts/2014/10/19/data-compression-with-arithmetic-coding.html

 It has been modified by Daniel Larimer for the specific purpose of compressing
 short names and the encoder has been updated to use precomputed tables that
change based on the prior element.

*/
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <psio/detail/method_model.hpp>
#include <string>
#include <string_view>

namespace psio::detail
{
   inline constexpr std::uint64_t seahash(std::string_view input)
   {
      auto g = [](std::uint64_t x)
      {
         std::uint64_t p = 0x6eed0e9da4d94a4fu;
         x *= p;
         x = x ^ ((x >> 32) >> (x >> 60));
         x *= p;
         return x;
      };
      std::uint64_t state[4] = {0x16f11fe89b0d677cu, 0xb480a793d8e6c86cu, 0x6fe2e5aaf078ebc9u,
                                0x14f994a4c5259381u};
      for (std::size_t i = 0; i < input.size(); i += 8)
      {
         std::uint64_t n     = 0;
         auto          bytes = std::min(input.size() - i, std::size_t{8});
         for (std::size_t j = 0; j < bytes; ++j)
         {
            n += static_cast<std::uint64_t>(static_cast<std::uint8_t>(input[i + j])) << (j * 8);
         }
         auto& item = state[(i / 8) % 4];
         item       = g(item ^ n);
      }
      return g(state[0] ^ state[1] ^ state[2] ^ state[3] ^ input.size());
   }

   namespace methods
   {
      inline constexpr std::uint64_t    tag       = std::uint64_t{1} << 63;
      inline constexpr unsigned         max_size  = 256;
      inline constexpr unsigned         num_words = std::size(offsets) - 1;
      inline constexpr unsigned         escape    = 38;
      inline constexpr std::string_view alphabet  = "abcdefghijklmnopqrstuvwxyz0123456789_";
      inline constexpr std::string_view hex       = "0123456789abcdef";

      constexpr std::string_view word(unsigned index)
      {
         return {dictionary + offsets[index], std::size_t(offsets[index + 1] - offsets[index])};
      }

      // Every token has at least three bytes. Search only the bucket of
      // words with the same two-byte prefix, keeping the longest match.
      constexpr unsigned match(std::string_view input)
      {
         if (input.size() < 3)
            return num_words;
         unsigned key    = input[0] * 256 + input[1];
         auto     prefix = [](unsigned i)
         {
            auto p = dictionary + offsets[i];
            return unsigned(p[0] * 256 + p[1]);
         };
         unsigned first = 0, last = num_words;
         while (first < last)
         {
            auto mid = (first + last) / 2;
            if (prefix(mid) < key)
               first = mid + 1;
            else
               last = mid;
         }
         unsigned best = num_words;
         for (unsigned i = first; i < num_words && prefix(i) == key; ++i)
            if (input.starts_with(word(i)))
               best = i;  // Lexicographic order puts an extension after its prefix.
         return best;
      }

      struct Row
      {
         const std::uint8_t* data;
         constexpr unsigned  total() const { return data[20] + (data[21] << 8); }
         constexpr unsigned  weight(unsigned i) const
         {
            return 1u << ((data[i / 2] >> (4 * (i % 2))) & 15);
         }
         constexpr unsigned start(unsigned i) const
         {
            unsigned result = 0;
            for (unsigned j = 0; j < i / 2; ++j)
            {
               auto pair = data[j];
               result += (1u << (pair & 15)) + (1u << (pair >> 4));
            }
            if (i % 2)
               result += 1u << (data[i / 2] & 15);
            return result;
         }
      };

      struct Range
      {
         static constexpr std::uint32_t quarter = 1u << 30;
         static constexpr std::uint32_t half    = 2 * quarter;
         std::uint32_t                  low = 0, high = UINT32_MAX;
         constexpr std::uint64_t        width() const { return std::uint64_t{high} - low + 1; }
         constexpr void                 narrow(unsigned start, unsigned end, unsigned total)
         {
            auto span = width();
            high      = static_cast<std::uint32_t>(low + span * end / total - 1);
            low       = static_cast<std::uint32_t>(low + span * start / total);
         }
         constexpr bool ready() const
         {
            return high < half || low >= half || (low >= quarter && high < 3 * quarter);
         }
         constexpr bool middle() const { return low < half && high >= half; }
         constexpr void shift()
         {
            if (middle())
            {
               low -= quarter;
               high -= quarter;
            }
            low <<= 1;
            high = (high << 1) | 1;
         }
      };

      // Encode canonical input, returning zero only if the code cannot fit.
      constexpr std::uint64_t encode(std::string_view s)
      {
         Range         r;
         std::uint64_t bits   = 0;
         unsigned      shifts = 0, pending = 0, prev = 0;
         auto          emit = [&](bool bit)
         {
            bits = (bits << 1) | bit;
            while (pending)
            {
               bits = (bits << 1) | !bit;
               --pending;
            }
         };
         auto write = [&](unsigned start, unsigned end, unsigned total)
         {
            r.narrow(start, end, total);
            while (r.ready())
            {
               if (++shifts > 61)  // two final bits, including the deferred bit
                  return false;
               if (r.middle())
                  ++pending;
               else
                  emit(r.low >= Range::half);
               r.shift();
            }
            return true;
         };
         for (;;)
         {
            auto     index  = match(s);
            unsigned symbol = s.empty() ? 0
                              : index < num_words
                                  ? escape
                                  : static_cast<unsigned>(alphabet.find(s.front()) + 1);
            Row      row{model[prev]};
            auto     start = row.start(symbol);
            if (!write(start, start + row.weight(symbol), row.total()))
               return 0;
            if (!symbol)
               break;
            if (symbol == escape && !write(index, index + 1, num_words))
               return 0;
            s.remove_prefix(symbol == escape ? word(index).size() : 1);
            prev = symbol;
         }
         ++pending;
         emit(r.low >= Range::quarter);
         return bits << (61 - shifts);
      }

      inline std::string decode(std::uint64_t number)
      {
         Range         r;
         std::uint32_t code = static_cast<std::uint32_t>(number >> 31);
         std::uint64_t tail = number << 33;
         std::string   result;
         unsigned      prev   = 0;
         auto          scaled = [&](unsigned total)
         { return unsigned(((std::uint64_t{code} - r.low + 1) * total - 1) / r.width()); };
         auto read = [&](unsigned start, unsigned end, unsigned total)
         {
            r.narrow(start, end, total);
            while (r.ready())
            {
               if (r.middle())
                  code -= Range::quarter;
               r.shift();
               code = (code << 1) | static_cast<std::uint32_t>(tail >> 63);
               tail <<= 1;
            }
         };
         while (result.size() <= max_size)
         {
            Row      row{model[prev]};
            unsigned point  = scaled(row.total());
            unsigned symbol = 0, start = 0, end = row.weight(0);
            while (end <= point)
            {
               start = end;
               end += row.weight(++symbol);
            }
            if (!symbol)
               return !result.empty() && encode(result) == number ? result : std::string{};
            read(start, end, row.total());
            if (symbol == escape)
            {
               unsigned index = scaled(num_words);
               read(index, index + 1, num_words);
               if (word(index).size() > max_size - result.size())
                  return {};
               result += word(index);
            }
            else
               result += alphabet[symbol - 1];
            prev = symbol;
         }
         return {};
      }
   }  // namespace methods

   inline constexpr bool is_hash_name(std::uint64_t number)
   {
      return (number & methods::tag) != 0;
   }

   inline constexpr std::uint64_t method_to_number(std::string_view input)
   {
      if (input.empty() || input.size() > methods::max_size)
         return 0;
      if (input.front() == '#')
      {
         if (input.size() != 17)
            return 0;
         std::uint64_t value = 0;
         for (auto c : input.substr(1))
         {
            auto digit = methods::hex.find(c);
            if (digit == std::string_view::npos)
               return 0;
            value = (value << 4) | digit;
         }
         return is_hash_name(value) ? value : 0;
      }
      char buf[methods::max_size];
      for (std::size_t i = 0; i < input.size(); ++i)
      {
         char c = input[i];
         if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
         if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_')
            return 0;
         buf[i] = c;
      }
      std::string_view canonical{buf, input.size()};
      if (auto direct = methods::encode(canonical))
         return direct;
      return seahash(canonical) | methods::tag;
   }

   inline std::string number_to_method(std::uint64_t number)
   {
      if (!number)
         return {};
      if (!is_hash_name(number))
         return methods::decode(number);
      std::string result(17, '#');
      for (unsigned i = 16; i; --i, number >>= 4)
         result[i] = methods::hex[number & 15];
      return result;
   }
}  // namespace psio::detail
