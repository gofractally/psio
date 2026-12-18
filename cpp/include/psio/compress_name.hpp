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
   // XXH64 with seed 0: the hash behind a method name that does not compress.
   inline constexpr std::uint64_t xxh64(std::string_view input)
   {
      constexpr std::uint64_t p1 = 0x9E3779B185EBCA87u;
      constexpr std::uint64_t p2 = 0xC2B2AE3D27D4EB4Fu;
      constexpr std::uint64_t p3 = 0x165667B19E3779F9u;
      constexpr std::uint64_t p4 = 0x85EBCA77C2B2AE63u;
      constexpr std::uint64_t p5 = 0x27D4EB2F165667C5u;
      auto rotl = [](std::uint64_t x, unsigned r) { return (x << r) | (x >> (64 - r)); };
      auto read = [&](std::size_t at, std::size_t bytes)
      {
         std::uint64_t n = 0;
         for (std::size_t j = 0; j < bytes; ++j)
            n |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(input[at + j])) << (j * 8);
         return n;
      };
      auto round = [&](std::uint64_t acc, std::uint64_t lane)
      { return rotl(acc + lane * p2, 31) * p1; };

      const std::size_t size = input.size();
      std::size_t       at   = 0;
      std::uint64_t     hash = p5;
      if (size >= 32)
      {
         std::uint64_t v[4] = {p1 + p2, p2, 0, std::uint64_t{0} - p1};
         for (; at + 32 <= size; at += 32)
            for (std::size_t i = 0; i < 4; ++i)
               v[i] = round(v[i], read(at + 8 * i, 8));
         hash = rotl(v[0], 1) + rotl(v[1], 7) + rotl(v[2], 12) + rotl(v[3], 18);
         for (std::size_t i = 0; i < 4; ++i)
            hash = (hash ^ round(0, v[i])) * p1 + p4;
      }
      hash += size;
      for (; at + 8 <= size; at += 8)
         hash = rotl(hash ^ round(0, read(at, 8)), 27) * p1 + p4;
      if (at + 4 <= size)
      {
         hash = rotl(hash ^ (read(at, 4) * p1), 23) * p2 + p3;
         at += 4;
      }
      for (; at < size; ++at)
         hash = rotl(hash ^ (read(at, 1) * p5), 11) * p1;
      hash ^= hash >> 33;
      hash *= p2;
      hash ^= hash >> 29;
      hash *= p3;
      hash ^= hash >> 32;
      return hash;
   }

   namespace methods
   {
      inline constexpr std::uint64_t    tag       = std::uint64_t{1} << 63;
      inline constexpr unsigned         max_size  = 256;
      inline constexpr unsigned         num_words = std::size(offsets) - 1;
      inline constexpr unsigned         escape    = 38;
      inline constexpr std::string_view alphabet  = "abcdefghijklmnopqrstuvwxyz0123456789_";
      // The digits of the '#' text: lowercase RFC 4648 base32. The text is
      // '#', one digit for the top 4 bits and twelve digits of 5 bits each.
      inline constexpr std::string_view base32    = "abcdefghijklmnopqrstuvwxyz234567";
      inline constexpr unsigned         text_size = 14;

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

      // The name whose arithmetic code is exactly `number`, written to
      // `out` (max_size bytes). Returns its length; zero means the number
      // is not the code of any name. Each pass adds at least one byte, so
      // the loop ends within max_size + 1 passes for every input.
      constexpr unsigned decode(std::uint64_t number, char* out)
      {
         if (!number || (number & tag))  // no arithmetic code is zero or tagged
            return 0;
         Range         r;
         std::uint32_t code = static_cast<std::uint32_t>(number >> 31);
         std::uint64_t tail = number << 33;
         unsigned      size = 0, prev = 0;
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
         for (;;)
         {
            Row      row{model[prev]};
            unsigned point  = scaled(row.total());
            unsigned symbol = 0, start = 0, end = row.weight(0);
            while (end <= point)
            {
               start = end;
               end += row.weight(++symbol);
            }
            // Reject alternate segmentations and nonzero padding.
            if (!symbol)
               return size && encode({out, size}) == number ? size : 0;
            read(start, end, row.total());
            if (symbol == escape)
            {
               unsigned index = scaled(num_words);
               read(index, index + 1, num_words);
               auto w = word(index);
               if (w.size() > max_size - size)
                  return 0;
               for (char c : w)
                  out[size++] = c;
            }
            else
            {
               if (size == max_size)
                  return 0;
               out[size++] = alphabet[symbol - 1];
            }
            prev = symbol;
         }
      }

      // Whether the number is the code of a name.
      constexpr bool readable(std::uint64_t number)
      {
         char buf[max_size] = {};
         return decode(number, buf) != 0;
      }

      inline std::string decode(std::uint64_t number)
      {
         char buf[max_size];
         return std::string(buf, decode(number, buf));
      }
   }  // namespace methods

   inline constexpr bool is_hash_name(std::uint64_t number)
   {
      return (number & methods::tag) != 0;
   }

   // Every nonzero number has exactly one text: its name if it is the
   // arithmetic code of one, otherwise '#' and thirteen lowercase base32
   // digits (a-z, 2-7), most significant first: the first is the top 4 bits,
   // each of the others 5 bits. The '#' form is accepted only for a number that has no name,
   // so method_to_number(number_to_method(n)) == n for every n. Empty and
   // invalid text give 0, and 0 gives the empty text.
   inline constexpr std::uint64_t method_to_number(std::string_view input)
   {
      if (input.empty() || input.size() > methods::max_size)
         return 0;
      if (input.front() == '#')
      {
         if (input.size() != methods::text_size)
            return 0;
         std::uint64_t value = 0;
         for (auto c : input.substr(1))
         {
            auto digit = methods::base32.find(c);
            if (digit == std::string_view::npos)
               return 0;
            value = (value << 5) | digit;
         }
         if (methods::base32.find(input[1]) > 15)  // the first digit is 4 bits
            return 0;
         // The name is the only text of a number that has one.
         return methods::readable(value) ? 0 : value;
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
      return xxh64(canonical) | methods::tag;
   }

   inline std::string number_to_method(std::uint64_t number)
   {
      if (!number)
         return {};
      char buf[methods::max_size];
      if (auto size = methods::decode(number, buf))
         return std::string(buf, size);
      std::string result(methods::text_size, '#');
      for (unsigned i = methods::text_size - 1; i; --i, number >>= 5)
         result[i] = methods::base32[number & 31];
      return result;
   }
}  // namespace psio::detail
