// psio/graphql/pql.hpp — what a request must not be able to do, whatever it
// holds: give an argument a value its type does not have, get an answer
// larger than the service allows, or have part of a mutation run before the
// request is refused for what follows.
//
// The requests are built by hand, so that they hold what no client writes.

#include <psio/graphql/pql.hpp>

#include <catch.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace hd
{
   enum class Level : std::int8_t { low = -1, mid = 0, high = 1 };
   PSIO_REFLECT_ENUM(Level, low, mid, high)

   struct Row
   {
      std::string  name;
      std::uint32_t n = 0;
   };
   PSIO_REFLECT(Row, name, n)

   struct Query
   {
      std::int32_t tiny(std::int8_t v) const { return v; }
      std::int32_t small(std::int16_t v) const { return v; }
      std::int32_t byte(std::uint8_t v) const { return v; }
      double       ratio(double v) const { return v; }
      bool         flag(bool v) const { return v; }
      std::int32_t maybe(std::optional<std::int8_t> v) const { return v ? *v : 1000; }
      std::string  blob(std::uint32_t n) const { return std::string(n, 'x'); }
      std::vector<std::uint64_t> numbers(std::uint32_t n) const { return std::vector<std::uint64_t>(n, 7); }
      std::vector<Row> rows(std::uint32_t n) const { return std::vector<Row>(n, Row{"a row's name", 1}); }
      std::vector<std::string> names(std::uint32_t n) const
      {
         return std::vector<std::string>(n, "a name that is not short");
      }
      // (For the parameter tests below; after the fields above, whose slots they keep.)
      std::int32_t level(Level v) const { return static_cast<std::int32_t>(v); }
      std::int32_t size(std::string text) const { return static_cast<std::int32_t>(text.size()); }
      std::int32_t count(std::optional<std::vector<std::string>> words) const
      {
         return words ? static_cast<std::int32_t>(words->size()) : -1;
      }
      std::int32_t sum(std::int32_t a, std::optional<std::int32_t> b, std::optional<std::int32_t> c) const
      {
         return a + (b ? *b : 100) + (c ? *c : 10000);
      }
   };
   PSIO_REFLECT(Query,
                method(tiny, v),
                method(small, v),
                method(byte, v),
                method(ratio, v),
                method(flag, v),
                method(maybe, v),
                method(blob, n),
                method(numbers, n),
                method(rows, n),
                method(names, n),
                method(level, v),
                method(size, text),
                method(count, words),
                method(sum, a, b, c))

   struct Mutation
   {
      std::int32_t counter = 0;
      std::string  last;

      std::int32_t bump(std::int32_t by)
      {
         counter += by;
         return counter;
      }
      std::int32_t note(std::string text)
      {
         last = std::move(text);
         return ++counter;
      }
      std::int32_t step(std::int8_t by)
      {
         counter += by;
         return counter;
      }
   };
   PSIO_REFLECT(Mutation,
                attr(counter, psio::graphql::hidden),
                attr(last, psio::graphql::hidden),
                method(bump, by),
                method(note, text),
                method(step, by))
}  // namespace hd

namespace
{
   using svc = psio::graphql::pql::service<hd::Query, hd::Mutation>;
   using psio::graphql::pql::field_error;
   using psio::graphql::pql::limits;

   constexpr std::uint16_t SET = 0x1000, ARGS = 0x2000, LAST = 0x8000;
   // Query slots, in the order of the methods.
   enum : std::uint16_t { tiny, small_, byte_, ratio, flag, maybe, blob, numbers, rows, names, level, size_, count_, sum };
   // Mutation slots: the two hidden members keep theirs.
   enum : std::uint16_t { bump = 2, note = 3, step = 4 };

   struct request
   {
      std::uint8_t               operation = 0;
      std::vector<std::uint16_t> units;
      std::vector<char>          heap;

      // An argument unit: the value is `small` itself.
      static std::uint16_t immediate(unsigned param, unsigned value)
      {
         return static_cast<std::uint16_t>(LAST | (param << 10) | value);
      }
      // A field with one argument whose value is `small`.
      request& with(std::uint16_t slot, unsigned value)
      {
         units.push_back(slot | ARGS);
         units.push_back(immediate(0, value));
         return *this;
      }
      // A field with one argument whose value is these bytes in the heap.
      request& with_bytes(std::uint16_t slot, const void* data, std::size_t size)
      {
         units.push_back(slot | ARGS);
         units.push_back(static_cast<std::uint16_t>(LAST | (1u << 8)));
         units.push_back(static_cast<std::uint16_t>(heap.size()));
         heap.insert(heap.end(), static_cast<const char*>(data), static_cast<const char*>(data) + size);
         return *this;
      }
      template <typename T>
      request& with_value(std::uint16_t slot, T value)
      {
         return with_bytes(slot, &value, sizeof(value));
      }
      // ... whose value is a string: its byte count, then its bytes.
      request& with_text(std::uint16_t slot, std::string_view text)
      {
         std::string bytes(2, '\0');
         bytes[0] = static_cast<char>(text.size());
         bytes[1] = static_cast<char>(text.size() >> 8);
         bytes += text;
         return with_bytes(slot, bytes.data(), bytes.size());
      }
      std::vector<char> pql() const
      {
         std::vector<char> out{'p', 1, static_cast<char>(operation), 0};
         const auto put = [&](std::size_t v) {
            out.push_back(static_cast<char>(v));
            out.push_back(static_cast<char>(v >> 8));
         };
         put(units.size());
         put(heap.size());
         for (auto u : units)
            put(u);
         out.insert(out.end(), heap.begin(), heap.end());
         return out;
      }
      // The request body: no signature is known for a request made by hand,
      // so the answers below are those of `execute`.
   };

   struct outcome
   {
      const char*              refused = nullptr;
      std::vector<char>        data;
      std::vector<field_error> errors;
      explicit operator bool() const { return refused == nullptr; }
      // The last four bytes of the data: the value of a query's last Int.
      std::int32_t last_int() const
      {
         std::int32_t v = 0;
         REQUIRE(data.size() >= 4);
         std::memcpy(&v, data.data() + data.size() - 4, 4);
         return v;
      }
   };

   outcome ask(const request& r, const limits& lim = {})
   {
      outcome    o;
      hd::Query  q;
      o.refused = svc::execute(q, r.pql(), o.data, o.errors, lim);
      return o;
   }

   // A mutation, through the service's `answer` with the signature of its fields.
   std::vector<char> mutate(hd::Mutation& m, const request& r, std::uint64_t signature, const limits& lim = {})
   {
      hd::Query         q;
      std::vector<char> body(8);
      std::memcpy(body.data(), &signature, 8);
      const auto pql = r.pql();
      body.insert(body.end(), pql.begin(), pql.end());
      return svc::answer(q, m, body, lim);
   }

   // The signature of a request: that of the fields it uses, folded in order.
   std::uint64_t signature_of(const psio::graphql::pql::published_schema& schema, std::uint32_t object,
                              std::initializer_list<std::uint16_t> slots)
   {
      std::uint64_t state = psio::graphql::pql::signature_start;
      for (auto slot : slots)
      {
         const auto& field = schema.objects[object].slots[slot];
         REQUIRE(field.has_value());
         state = psio::graphql::pql::fold(state, field->signature);
      }
      return state;
   }
}  // namespace

TEST_CASE("pql hardening: an integer argument is a value of its type or the request is refused", "[graphql][pql]")
{
   // In range: the value itself.
   REQUIRE(ask(request{}.with(tiny, 127)).last_int() == 127);
   REQUIRE(ask(request{}.with(tiny, 0)).last_int() == 0);
   REQUIRE(ask(request{}.with_value<std::int8_t>(tiny, -56)).last_int() == -56);
   REQUIRE(ask(request{}.with(small_, 200)).last_int() == 200);
   REQUIRE(ask(request{}.with(byte_, 255)).last_int() == 255);
   REQUIRE(ask(request{}.with(maybe, 5)).last_int() == 5);

   // 128..255 is not an int8: it is not -128..-1.
   for (unsigned v = 128; v < 256; ++v)
   {
      INFO(v);
      const auto direct = ask(request{}.with(tiny, v));
      REQUIRE_FALSE(direct);
      const auto inside = ask(request{}.with(maybe, v));
      REQUIRE_FALSE(inside);
   }
   // A float and a bool are not written as small integers.
   REQUIRE_FALSE(ask(request{}.with(ratio, 1)));
   REQUIRE_FALSE(ask(request{}.with(flag, 2)));
}

TEST_CASE("pql hardening: an answer is never larger than the service allows", "[graphql][pql]")
{
   for (std::size_t limit : {std::size_t{16}, std::size_t{64}, std::size_t{300}, std::size_t{4096}})
      for (std::uint16_t slot : {blob, numbers, names})
         for (std::uint32_t n : {0u, 1u, 3u, 9u, 40u, 200u, 5000u})
         {
            INFO("limit " << limit << " slot " << slot << " n " << n);
            limits lim;
            lim.max_response_bytes = limit;
            const auto got = ask(request{}.with_value(slot, n), lim);
            if (got)
               REQUIRE(got.data.size() <= limit);
         }
   // A list of records: a selection set of both fields under `rows`.
   for (std::size_t limit : {std::size_t{16}, std::size_t{64}, std::size_t{300}, std::size_t{4096}})
      for (std::uint32_t n : {0u, 1u, 3u, 9u, 40u, 200u, 5000u})
      {
         INFO("limit " << limit << " rows " << n);
         request r;
         r.units = {static_cast<std::uint16_t>(rows | SET | ARGS), 2, static_cast<std::uint16_t>(LAST | (1u << 8)), 0,
                    0, 1};
         r.heap.resize(4);
         std::memcpy(r.heap.data(), &n, 4);
         limits lim;
         lim.max_response_bytes = limit;
         const auto got = ask(r, lim);
         if (got)
            REQUIRE(got.data.size() <= limit);
      }
   // What fits is answered.
   limits lim;
   lim.max_response_bytes = 4096;
   REQUIRE(ask(request{}.with_value(blob, std::uint32_t{100}), lim));
   REQUIRE(ask(request{}.with_value(numbers, std::uint32_t{100}), lim));
}

TEST_CASE("pql hardening: a mutation that is refused for an argument has run nothing", "[graphql][pql]")
{
   const auto schema = svc::schema();
   REQUIRE(schema.mutation.has_value());
   const std::uint32_t root = *schema.mutation;

   // The well-formed mutation runs, in order.
   {
      hd::Mutation m;
      request      r;
      r.operation = 1;
      r.with_value(bump, std::int32_t{5}).with_text(note, "hello").with(step, 3);
      const auto answer = mutate(m, r, signature_of(schema, root, {bump, note, step}));
      REQUIRE(answer.at(0) == 0);
      REQUIRE(m.counter == 9);
      REQUIRE(m.last == "hello");
   }
   // One field that changes the state, then one whose argument is not a value.
   const auto refused_untouched = [&](const char* what, auto&& second, std::uint16_t second_slot) {
      INFO(what);
      hd::Mutation m;
      request      r;
      r.operation = 1;
      r.with_value(bump, std::int32_t{5});
      second(r);
      const auto answer = mutate(m, r, signature_of(schema, root, {bump, second_slot}));
      REQUIRE(answer.at(0) == 1);
      CHECK(m.counter == 0);
      CHECK(m.last.empty());
   };
   refused_untouched("an int8 out of range", [](request& r) { r.with(step, 200); }, step);
   refused_untouched(
       "a string that is not text", [](request& r) { r.with_text(note, "\xff\xfe"); }, note);
   refused_untouched(
       "a string longer than the heap",
       [](request& r) {
          r.with_text(note, "abc");
          r.heap[r.heap.size() - 5] = 100;  // its byte count
       },
       note);
   refused_untouched(
       "an integer that runs past the heap",
       [](request& r) {
          r.with_value(bump, std::int32_t{1});
          r.heap.pop_back();
       },
       bump);
   refused_untouched(
       "null for a required argument",
       [](request& r) {
          r.units.push_back(bump | ARGS);
          r.units.push_back(static_cast<std::uint16_t>(LAST | (2u << 8)));
       },
       bump);
   refused_untouched(
       "a required argument that is missing", [](request& r) { r.units.push_back(bump); }, bump);
}

// ── Parameters: the values a request gives a prepared query ─────────────
//
// docs/pql.md 3. The requests are built by hand: a query with a parameter
// table, and the values after it.
namespace
{
   constexpr std::uint16_t REQUIRED = 1, DEFAULT = 2;

   struct prepared
   {
      std::uint8_t               operation = 0;
      std::vector<std::uint16_t> units, table;
      std::vector<char>          heap;
      struct given
      {
         enum { nothing, null, at, raw } kind;
         std::size_t value = 0;  // at: a position in `tail`; raw: the offset as written
      };
      std::vector<given> values;
      std::vector<char>  tail;  // the values, after their offsets

      // A parameter of the query: its flags and the heap offset of its default.
      prepared& declare(std::uint16_t flags = 0, std::uint16_t fallback = 0)
      {
         table.push_back(flags);
         table.push_back(fallback);
         return *this;
      }
      // A parameter whose default is these bytes, in the heap.
      prepared& declare_default(std::uint16_t flags, const void* data, std::size_t size)
      {
         declare(flags | DEFAULT, static_cast<std::uint16_t>(heap.size()));
         heap.insert(heap.end(), static_cast<const char*>(data), static_cast<const char*>(data) + size);
         return *this;
      }
      // A field whose one argument given is parameter `number`.
      prepared& use(std::uint16_t slot, unsigned number, unsigned argument = 0)
      {
         units.push_back(slot | ARGS);
         units.push_back(static_cast<std::uint16_t>(LAST | (argument << 10) | (3u << 8) | number));
         return *this;
      }
      // A field whose argument is these bytes in the heap.
      prepared& with_bytes(std::uint16_t slot, const void* data, std::size_t size)
      {
         units.push_back(slot | ARGS);
         units.push_back(static_cast<std::uint16_t>(LAST | (1u << 8)));
         units.push_back(static_cast<std::uint16_t>(heap.size()));
         heap.insert(heap.end(), static_cast<const char*>(data), static_cast<const char*>(data) + size);
         return *this;
      }
      // What the request gives the next parameter.
      prepared& nothing() { return values.push_back({given::nothing}), *this; }
      prepared& null() { return values.push_back({given::null}), *this; }
      prepared& raw(std::size_t offset) { return values.push_back({given::raw, offset}), *this; }
      prepared& give(const void* data, std::size_t size)
      {
         values.push_back({given::at, tail.size()});
         tail.insert(tail.end(), static_cast<const char*>(data), static_cast<const char*>(data) + size);
         return *this;
      }
      template <typename T>
      prepared& give_value(T value)
      {
         return give(&value, sizeof(value));
      }
      prepared& give_text(std::string_view text)
      {
         std::string bytes(2, '\0');
         bytes[0] = static_cast<char>(text.size());
         bytes[1] = static_cast<char>(text.size() >> 8);
         bytes += text;
         return give(bytes.data(), bytes.size());
      }

      static void put(std::vector<char>& out, std::size_t v)
      {
         out.push_back(static_cast<char>(v));
         out.push_back(static_cast<char>(v >> 8));
      }
      std::vector<char> query() const
      {
         std::vector<char> out{'p', 1, static_cast<char>(operation), static_cast<char>(table.size() / 2)};
         put(out, units.size());
         put(out, heap.size());
         for (auto u : units)
            put(out, u);
         for (auto u : table)
            put(out, u);
         out.insert(out.end(), heap.begin(), heap.end());
         return out;
      }
      std::vector<char> value_bytes() const
      {
         std::vector<char> out;
         put(out, values.size());
         const std::size_t start = 2 + 2 * values.size();
         for (const given& g : values)
            put(out, g.kind == given::nothing ? 0 : g.kind == given::null ? 1 : g.kind == given::raw ? g.value : start + g.value);
         out.insert(out.end(), tail.begin(), tail.end());
         return out;
      }
      // The query and the values of its parameters: what follows the signature.
      std::vector<char> pql() const
      {
         std::vector<char> out = query();
         const auto        v   = value_bytes();
         out.insert(out.end(), v.begin(), v.end());
         return out;
      }
   };

   outcome ask_bytes(std::span<const char> pql, const limits& lim = {})
   {
      // An exactly sized copy, so that the address sanitizer sees an overrun.
      const std::vector<char> exact(pql.begin(), pql.end());
      outcome                 o;
      hd::Query               q;
      o.data    = {'k'};
      o.refused = svc::execute(q, exact, o.data, o.errors, lim);
      if (o.refused)
         REQUIRE(o.data == std::vector<char>{'k'});  // a refused request has written nothing
      o.data.erase(o.data.begin());
      return o;
   }
   outcome ask(const prepared& r, const limits& lim = {}) { return ask_bytes(r.pql(), lim); }
   std::string why(const outcome& o) { return o.refused ? o.refused : ""; }

   std::vector<char> mutate_bytes(hd::Mutation& m, std::span<const char> pql, std::uint64_t signature)
   {
      hd::Query         q;
      std::vector<char> body(8);
      std::memcpy(body.data(), &signature, 8);
      body.insert(body.end(), pql.begin(), pql.end());
      return svc::answer(q, m, body);
   }
   std::string reason(const std::vector<char>& answer)
   {
      REQUIRE(!answer.empty());
      return answer[0] == 1 ? std::string(answer.begin() + 1, answer.end()) : std::string{};
   }
}  // namespace

TEST_CASE("pql hardening: a parameter is given, defaulted, null or refused as the table says", "[graphql][pql][prepared]")
{
   const std::int8_t seven = 7, minus = -56;
   // A value.
   CHECK(ask(prepared{}.declare(REQUIRED).use(tiny, 0).give_value(minus)).last_int() == -56);
   CHECK(ask(prepared{}.declare().use(maybe, 0).give_value(seven)).last_int() == 7);
   // Offset 0 with a default: the default, read from the heap.
   CHECK(ask(prepared{}.declare_default(0, &seven, 1).use(tiny, 0).nothing()).last_int() == 7);
   CHECK(ask(prepared{}.declare_default(REQUIRED, &seven, 1).use(tiny, 0).nothing()).last_int() == 7);
   CHECK(ask(prepared{}.declare_default(0, &seven, 1).use(tiny, 0).give_value(minus)).last_int() == -56);
   // Offset 0, required, no default.
   CHECK(why(ask(prepared{}.declare(REQUIRED).use(tiny, 0).nothing())) == "a required parameter has no value");
   CHECK(why(ask(prepared{}.declare(REQUIRED).use(maybe, 0).nothing())) == "a required parameter has no value");
   // Offset 0, neither: the argument is not given.
   CHECK(ask(prepared{}.declare().use(maybe, 0).nothing()).last_int() == 1000);
   CHECK(why(ask(prepared{}.declare().use(tiny, 0).nothing())) == "a required argument is missing");
   // Offset 1: null, unless the parameter was declared non-null.
   CHECK(why(ask(prepared{}.declare(REQUIRED).use(maybe, 0).null())) == "null for a parameter that is not nullable");
   CHECK(why(ask(prepared{}.declare_default(REQUIRED, &seven, 1).use(maybe, 0).null())) ==
         "null for a parameter that is not nullable");
   CHECK(ask(prepared{}.declare().use(maybe, 0).null()).last_int() == 1000);
   CHECK(ask(prepared{}.declare_default(0, &seven, 1).use(maybe, 0).null()).last_int() == 1000);
   CHECK(why(ask(prepared{}.declare().use(tiny, 0).null())) == "null for an argument that is not optional");

   // An offset inside the offsets, or past the values.
   const char* const outside = "a parameter value outside the request's values";
   for (std::size_t offset : {2u, 3u, 4u, 5u})
   {
      INFO(offset);
      CHECK(why(ask(prepared{}.declare().declare().use(maybe, 0).raw(offset).give_value(seven))) == outside);
   }
   CHECK(ask(prepared{}.declare().declare().use(maybe, 0).raw(6).give_value(seven)).last_int() == 7);
   CHECK(why(ask(prepared{}.declare().declare().use(maybe, 0).raw(8).give_value(seven))) == outside);
   CHECK(why(ask(prepared{}.declare().use(maybe, 0).raw(0xFFFF))) == outside);
   // At the very end: inside the values, with no byte to read.
   CHECK(why(ask(prepared{}.declare().declare().use(maybe, 0).raw(7).give_value(seven))) ==
         "an argument value outside the heap");
   // A value that runs past the values.
   {
      prepared r;
      r.declare(REQUIRED).use(blob, 0).give_value(std::uint32_t{3});
      CHECK(ask(r));
      r.tail.pop_back();
      CHECK(why(ask(r)) == "an argument value outside the heap");
      prepared s;
      s.declare(REQUIRED).use(size_, 0).give_text("abc");
      CHECK(ask(s).last_int() == 3);
      s.tail[0] = 4;  // its byte count
      CHECK(why(ask(s)) == "an argument value outside the heap");
      s.tail[0] = 3;
      s.tail.pop_back();
      CHECK(why(ask(s)) == "an argument value outside the heap");
      s.tail.resize(1);  // half a byte count
      CHECK(why(ask(s)) == "an argument value outside the heap");
   }
   // Bytes no parameter uses are not looked at; two parameters may share bytes.
   {
      prepared r;
      r.declare(REQUIRED).declare().use(tiny, 0).use(maybe, 1).give_value(seven);
      r.raw(6);
      r.tail.insert(r.tail.end(), {'\xff', '\xfe', '\xfd'});
      CHECK(ask(r).last_int() == 7);
   }
   // A parameter no argument uses: its value is not read, whatever it is.
   CHECK(ask(prepared{}.declare(REQUIRED).declare(REQUIRED).use(tiny, 0).give_value(seven).nothing()).last_int() == 7);
   CHECK(ask(prepared{}.declare(REQUIRED).declare().use(tiny, 0).give_value(seven).raw(3)).last_int() == 7);

   // The same parameter for several arguments, and beside values in the query.
   {
      prepared r;
      r.declare(REQUIRED).declare();
      const std::int32_t forty = 40;
      r.units = {static_cast<std::uint16_t>(sum | ARGS),
                 static_cast<std::uint16_t>((0u << 10) | (3u << 8) | 0),         // a: $0
                 static_cast<std::uint16_t>((1u << 10) | (3u << 8) | 0),         // b: $0
                 static_cast<std::uint16_t>(LAST | (2u << 10) | (3u << 8) | 1),  // c: $1
                 static_cast<std::uint16_t>(sum | ARGS),
                 static_cast<std::uint16_t>((0u << 10) | (1u << 8)), 0,          // a: 40, in the heap
                 static_cast<std::uint16_t>(LAST | (1u << 10) | (3u << 8) | 1)}; // b: $1
      r.heap.resize(4);
      std::memcpy(r.heap.data(), &forty, 4);
      r.give_value(std::int32_t{3}).give_value(std::int32_t{500});
      auto got = ask(r);
      REQUIRE(got);
      CHECK(got.last_int() == 40 + 500 + 10000);
      r.values[1] = {prepared::given::nothing};
      got         = ask(r);
      REQUIRE(got);
      CHECK(got.last_int() == 40 + 100 + 10000);
      std::int32_t first = 0;
      std::memcpy(&first, got.data.data() + got.data.size() - 8, 4);
      CHECK(first == 3 + 3 + 10000);
   }
}

TEST_CASE("pql hardening: the values of a request are whole, or the request is refused", "[graphql][pql][prepared]")
{
   const std::int8_t seven = 7;
   const prepared    good  = prepared{}.declare(REQUIRED).declare().use(tiny, 0).use(maybe, 1).give_value(seven).null();
   REQUIRE(ask(good).last_int() == 1000);
   const std::vector<char> query = good.query(), values = good.value_bytes();
   const auto with = [&](std::vector<char> v) {
      std::vector<char> out = query;
      out.insert(out.end(), v.begin(), v.end());
      return why(ask_bytes(out));
   };
   // Cut short: fewer than 2 + 2P bytes.
   for (std::size_t n = 0; n < 6; ++n)
   {
      INFO(n);
      CHECK(with({values.begin(), values.begin() + static_cast<std::ptrdiff_t>(n)}) ==
            "the parameter values are cut short");
   }
   CHECK(with({values.begin(), values.begin() + 6}) == "an argument value outside the heap");
   // Fewer bytes than the query itself.
   for (std::size_t n = 0; n < query.size(); ++n)
   {
      const outcome cut = ask_bytes({query.data(), n});
      INFO(n);
      CHECK(why(cut) == (n < 8 ? "not a pql query" : "the size does not match the header"));
   }
   // Not one value per parameter.
   for (std::uint16_t count : {0, 1, 3, 255, 256, 0xFFFF})
   {
      std::vector<char> v = values;
      v[0]                = static_cast<char>(count);
      v[1]                = static_cast<char>(count >> 8);
      CHECK(with(v) == "the request does not give one value per parameter");
   }
   // More than 65535 bytes: 16-bit offsets could not address them.
   {
      std::vector<char> v = values;
      v.resize(0xFFFF, 0);
      CHECK(with(v) == "");
      v.push_back(0);
      CHECK(with(v) == "the parameter values are larger than a request can carry");
      v.resize(200'000, 0);
      CHECK(with(v) == "the parameter values are larger than a request can carry");
      // The last byte of the largest values is a parameter's.
      prepared far = prepared{}.declare(REQUIRED).use(tiny, 0).raw(0xFFFE);
      far.tail.assign(0xFFFF - 4, 9);
      CHECK(ask(far).last_int() == 9);
      far.values[0].value = 0xFFFF;
      CHECK(why(ask(far)) == "an argument value outside the heap");
   }
   // A table that is not one.
   const char* const unreadable = "a parameter the service cannot read";
   for (std::uint16_t flags : {4, 5, 8, 0x80, 0x100, 0x8000, 0xFFFF, 0xFFFC})
   {
      INFO(flags);
      CHECK(why(ask(prepared{}.declare(flags).use(tiny, 0).give_value(seven))) == unreadable);
      // ... even for a parameter nothing uses.
      CHECK(why(ask(prepared{}.declare(REQUIRED).declare(flags).use(tiny, 0).give_value(seven).nothing())) == unreadable);
   }
   // A default offset without the flag; a default past the heap.
   CHECK(why(ask(prepared{}.declare(0, 1).use(tiny, 0).give_value(seven))) == unreadable);
   CHECK(why(ask(prepared{}.declare(REQUIRED, 0xFFFF).use(tiny, 0).give_value(seven))) == unreadable);
   CHECK(why(ask(prepared{}.declare(DEFAULT, 1).use(tiny, 0).give_value(seven))) == unreadable);
   CHECK(why(ask(prepared{}.declare(DEFAULT, 0xFFFF).use(tiny, 0).nothing())) == unreadable);
   {
      prepared r;
      r.declare_default(0, &seven, 1).use(tiny, 0).nothing();
      CHECK(ask(r).last_int() == 7);
      r.table[1] = 1;  // the heap's end: inside the query, with no byte to read
      CHECK(why(ask(r)) == "an argument value outside the heap");
      r.table[1] = 2;
      CHECK(why(ask(r)) == unreadable);
      // A default is not read when the request gives a value.
      r.table[1] = 1;
      r.values[0] = {prepared::given::at, 0};
      r.tail      = {5};
      CHECK(ask(r).last_int() == 5);
   }
   // An argument that names a parameter the query does not have.
   CHECK(why(ask(prepared{}.declare(REQUIRED).use(tiny, 1).give_value(seven))) == "no such parameter");
   CHECK(why(ask(prepared{}.declare(REQUIRED).use(tiny, 255).give_value(seven))) == "no such parameter");
   // ... and in a query without parameters, what it always was.
   CHECK(why(ask_bytes(prepared{}.use(tiny, 0).query())) == "no such argument");
   // A query without parameters has nothing after its heap.
   {
      std::vector<char> plain = request{}.with(tiny, 5).pql();
      CHECK(why(ask_bytes(plain)) == "");
      plain.insert(plain.end(), {0, 0});
      CHECK(why(ask_bytes(plain)) == "the size does not match the header");
   }
}

TEST_CASE("pql hardening: a value is read from where it belongs", "[graphql][pql][prepared]")
{
   const std::int8_t  seven = 7;
   const std::uint32_t three = 3;
   const char* const   outside = "an argument value outside the heap";
   // An integer in the heap whose last bytes would be the values'.
   {
      prepared r;
      r.declare().use(maybe, 0).with_bytes(blob, &three, 4).give_value(seven);
      REQUIRE(ask(r));
      for (int cut = 1; cut <= 4; ++cut)
      {
         INFO(cut);
         r.heap.pop_back();  // the offset stays; the bytes after it are now the values'
         CHECK(why(ask(r)) == outside);
      }
   }
   // A string in the heap whose count reaches into the values.
   {
      prepared r;
      r.declare().use(maybe, 0).give_value(seven);
      const char text[] = {3, 0, 'a', 'b', 'c'};
      r.with_bytes(size_, text, 5);
      r.tail.insert(r.tail.end(), 300, 'x');  // plenty of bytes after the heap
      REQUIRE(ask(r).last_int() == 3);
      for (unsigned count : {4u, 5u, 6u, 100u, 300u})
      {
         INFO(count);
         r.heap[0] = static_cast<char>(count);
         r.heap[1] = static_cast<char>(count >> 8);
         CHECK(why(ask(r)) == outside);
      }
      // Its count at the heap's end, or across it.
      r.heap[0] = 3, r.heap[1] = 0;
      r.heap.resize(1);
      CHECK(why(ask(r)) == outside);
      r.heap.clear();
      CHECK(why(ask(r)) == outside);
   }
   // The same without parameters: past the heap there is nothing.
   {
      request r;
      r.with_value(blob, three);
      r.heap.pop_back();
      CHECK(why(ask_bytes(r.pql())) == outside);
   }
   // A default at the heap's end does not read the values either.
   {
      prepared r;
      r.declare_default(0, &three, 4).use(blob, 0).nothing();
      r.tail.insert(r.tail.end(), 16, 1);
      REQUIRE(ask(r));
      r.heap.pop_back();
      CHECK(why(ask(r)) == outside);
      r.heap.clear();
      CHECK(why(ask(r)) == outside);
   }
   // A parameter's offset is from the start of the values: the smallest one
   // that is read is past the offsets, and so past the heap.
   {
      prepared r;
      r.declare(REQUIRED).use(blob, 0).give_value(three);
      const std::uint32_t big = 0x7FFFFFFF;  // if the heap were read, the answer would be refused for its size
      r.heap.insert(r.heap.end(), reinterpret_cast<const char*>(&big), reinterpret_cast<const char*>(&big) + 4);
      for (std::size_t offset = 2; offset < 4; ++offset)
      {
         r.values[0] = {prepared::given::raw, offset};
         CHECK(why(ask(r)) == "a parameter value outside the request's values");
      }
      r.values[0] = {prepared::given::raw, 4};
      CHECK(ask(r).data.size() >= 3);
   }
}

TEST_CASE("pql hardening: the same wrong value is refused the same way in the heap and as a parameter",
          "[graphql][pql][prepared]")
{
   struct probe
   {
      const char*       what;
      std::uint16_t     slot;
      std::vector<char> bytes;
   };
   const auto text = [](std::string_view s) {
      std::vector<char> out{static_cast<char>(s.size()), static_cast<char>(s.size() >> 8)};
      out.insert(out.end(), s.begin(), s.end());
      return out;
   };
   const auto number = [](auto v) {
      std::vector<char> out(sizeof(v));
      std::memcpy(out.data(), &v, sizeof(v));
      return out;
   };
   std::vector<probe> probes = {
      {"an int8", tiny, {'\x7f'}},
      {"a negative int8", tiny, {'\x80'}},
      {"an int8 with no byte", tiny, {}},
      {"an int16", small_, number(std::int16_t{-300})},
      {"half an int16", small_, {1}},
      {"a byte", byte_, {'\xff'}},
      {"a double", ratio, number(2.5)},
      {"a double that is not a number", ratio, number(std::numeric_limits<double>::quiet_NaN())},
      {"seven bytes of a double", ratio, {1, 2, 3, 4, 5, 6, 7}},
      {"false", flag, {0}},
      {"true", flag, {1}},
      {"a boolean that is neither", flag, {2}},
      {"a boolean that is 255", flag, {'\xff'}},
      {"an optional int8", maybe, {5}},
      {"an optional int8 with no byte", maybe, {}},
      {"an enum value", level, {'\xff'}},
      {"an enum value", level, {1}},
      {"an enum value that is not one", level, {2}},
      {"an enum value that is not one", level, {'\x80'}},
      {"text", size_, text("hello")},
      {"no text", size_, text("")},
      {"text that is UTF-8", size_, text("caf\xC3\xA9")},
      {"text that is not UTF-8", size_, text("\xff\xfe")},
      {"text cut inside a character", size_, text("caf\xC3")},
      {"an overlong encoding", size_, text("\xC0\x80")},
      {"a surrogate", size_, text("\xED\xA0\x80")},
      {"text with only its count", size_, {5, 0}},
      {"text with half a count", size_, {5}},
      {"text with nothing", size_, {}},
      {"a count of words", blob, number(std::uint32_t{4})},
      {"three bytes of a u32", blob, {1, 2, 3}},
      // A list of strings: 4-byte offsets, then the strings.
      {"no words", count_, text("")},
      {"words that are not a list", count_, text("\x01\x02\x03")},
      {"words whose offsets point nowhere", count_, text(std::string("\x08\x00\x00\x00\xff\xff\x00\x00", 8))},
      {"a word that is not text", count_, text(std::string("\x04\x00\x00\x00\xff\xfe", 6))},
      {"one word", count_, text(std::string("\x04\x00\x00\x00ok", 6))},
   };
   std::size_t accepted = 0, refused = 0;
   for (const probe& p : probes)
   {
      INFO(p.what);
      // In the query's heap ...
      request in_heap;
      in_heap.with_bytes(p.slot, p.bytes.data(), p.bytes.size());
      const outcome a = ask_bytes(in_heap.pql());
      // ... as the value of a parameter, declared required or not ...
      for (std::uint16_t flags : {std::uint16_t{0}, REQUIRED})
      {
         const outcome b = ask(prepared{}.declare(flags).use(p.slot, 0).give(p.bytes.data(), p.bytes.size()));
         CHECK(why(b) == why(a));
         CHECK(b.data == a.data);
         CHECK(b.errors == a.errors);
      }
      // ... as a parameter's default, and after other values.
      const outcome c = ask(prepared{}.declare_default(0, p.bytes.data(), p.bytes.size()).use(p.slot, 0).nothing());
      CHECK(why(c) == why(a));
      CHECK(c.data == a.data);
      const std::int8_t one = 1;
      const outcome d = ask(prepared{}.declare().declare(REQUIRED).use(p.slot, 1).give_value(one).give(
         p.bytes.data(), p.bytes.size()));
      CHECK(why(d) == why(a));
      CHECK(d.data == a.data);
      ++(a ? accepted : refused);
   }
   CHECK(accepted >= 14);
   CHECK(refused >= 14);
   // What is refused is refused for one of the two reasons an argument has.
   CHECK(why(ask(prepared{}.declare().use(flag, 0).give("\x02", 1))) == "an argument value that is not valid");
   CHECK(why(ask(prepared{}.declare().use(size_, 0).give("\x02\x00\xff\xfe", 4))) == "an argument value that is not valid");
   CHECK(why(ask(prepared{}.declare().use(ratio, 0).give("\x01\x02", 2))) == "an argument value outside the heap");
}

TEST_CASE("pql hardening: a mutation refused for a parameter has run nothing", "[graphql][pql][prepared]")
{
   const auto schema = svc::schema();
   REQUIRE(schema.mutation.has_value());
   const std::uint32_t root      = *schema.mutation;
   const std::uint64_t signature = signature_of(schema, root, {bump, note, step});
   const auto make = [] {
      prepared r;
      r.operation = 1;
      r.declare(REQUIRED).declare(REQUIRED).declare();
      r.use(bump, 0).use(note, 1).use(step, 2);
      return r;
   };
   // The well-formed mutation runs, in order, as the one with its values in it.
   {
      hd::Mutation m, n;
      prepared     r = make();
      r.give_value(std::int32_t{5}).give_text("hello").give_value(std::int8_t{3});
      const auto answer = mutate_bytes(m, r.pql(), signature);
      REQUIRE(answer.at(0) == 0);
      CHECK(m.counter == 9);
      CHECK(m.last == "hello");
      request same;
      same.operation = 1;
      same.with_value(bump, std::int32_t{5}).with_text(note, "hello").with_value(step, std::int8_t{3});
      CHECK(mutate(n, same, signature) == answer);
      CHECK(n.counter == 9);
   }
   const auto refused_untouched = [&](const char* what, const char* expected, auto&& change) {
      INFO(what);
      hd::Mutation m;
      prepared     r = make();
      r.give_value(std::int32_t{5}).give_text("hello").give_value(std::int8_t{3});
      change(r);
      const auto answer = mutate_bytes(m, r.pql(), signature);
      CHECK(reason(answer) == expected);
      CHECK(m.counter == 0);
      CHECK(m.last.empty());
   };
   refused_untouched("the last field's parameter has no value", "a required argument is missing",
                     [](prepared& r) { r.values[2] = {prepared::given::nothing}; });
   refused_untouched("the last field's parameter is null", "null for an argument that is not optional",
                     [](prepared& r) { r.values[2] = {prepared::given::null}; });
   refused_untouched("a required parameter without a value", "a required parameter has no value",
                     [](prepared& r) { r.values[1] = {prepared::given::nothing}; });
   refused_untouched("null for a parameter declared non-null", "null for a parameter that is not nullable",
                     [](prepared& r) { r.values[1] = {prepared::given::null}; });
   refused_untouched("an offset inside the offsets", "a parameter value outside the request's values",
                     [](prepared& r) { r.values[2] = {prepared::given::raw, 4}; });
   refused_untouched("an offset past the values", "a parameter value outside the request's values",
                     [](prepared& r) { r.values[2] = {prepared::given::raw, 500}; });
   refused_untouched("the last value cut off", "an argument value outside the heap", [](prepared& r) { r.tail.pop_back(); });
   refused_untouched("a string that is not text", "an argument value that is not valid", [](prepared& r) {
      r.tail[6] = '\xff';
      r.tail[7] = '\xfe';
   });
   refused_untouched("a string longer than the values", "an argument value outside the heap",
                     [](prepared& r) { r.tail[4] = 100; });
   refused_untouched("a table with flags that mean nothing", "a parameter the service cannot read",
                     [](prepared& r) { r.table[4] = 0x10; });
   refused_untouched("one value too few", "the request does not give one value per parameter",
                     [](prepared& r) { r.values.pop_back(); });
   // With a signature, a parameter the query does not have is another service's query.
   {
      hd::Mutation m;
      prepared     r = make();
      r.give_value(std::int32_t{5}).give_text("hello").give_value(std::int8_t{3});
      r.units.back() = static_cast<std::uint16_t>(r.units.back() | 3);
      CHECK(mutate_bytes(m, r.pql(), signature) == std::vector<char>{char{2}});
      CHECK(m.counter == 0);
      r = make();
      r.give_value(std::int32_t{5}).give_text("hello").give_value(std::int8_t{3});
      CHECK(mutate_bytes(m, r.pql(), signature ^ 1) == std::vector<char>{char{2}});
      CHECK(m.counter == 0);
   }

   // Every prefix of a good request, every bit of it, and random bytes: an
   // answer every time, and a mutation that is not answered has run nothing.
   prepared good = make();
   good.give_value(std::int32_t{5}).give_text("hello").give_value(std::int8_t{3});
   const std::vector<char> pql = good.pql();
   std::size_t             tried = 0, ran = 0;
   const auto              attempt = [&](std::span<const char> bytes, std::uint64_t sig) {
      hd::Mutation            m;
      const std::vector<char> exact(bytes.begin(), bytes.end());
      const std::vector<char> answer = mutate_bytes(m, exact, sig);
      REQUIRE(!answer.empty());
      ++tried;
      if (answer[0] != 0)
      {
         // (A query sent where the mutation was: refused, too.)
         REQUIRE(m.counter == 0);
         REQUIRE(m.last.empty());
      }
      else
         ++ran;
      // Without a signature: run or refused with a reason, nothing written when refused.
      hd::Mutation n;
      hd::Query    q;
      (void)svc::answer(q, n, exact);
      (void)ask_bytes(exact);
   };
   for (std::size_t n = 0; n <= pql.size(); ++n)
      attempt({pql.data(), n}, signature);
   for (std::size_t i = 0; i < pql.size(); ++i)
      for (int bit = 0; bit < 8; ++bit)
      {
         std::vector<char> bad = pql;
         bad[i]                = static_cast<char>(bad[i] ^ (1 << bit));
         attempt(bad, signature);
      }
   std::mt19937 rng{20261201};
   for (int i = 0; i < 20000; ++i)
   {
      std::vector<char> bad = pql;
      for (int k = 1 + static_cast<int>(rng() % 4); k > 0; --k)
      {
         // Mostly the table and the values, where a client's bytes are.
         const std::size_t from = rng() % 4 == 0 ? 0 : 8 + 2 * good.units.size();
         bad[from + rng() % (bad.size() - from)] = static_cast<char>(rng() % 3 == 0 ? rng() % 8 : rng());
      }
      if (rng() % 8 == 0)
         bad.resize(bad.size() + rng() % 9, static_cast<char>(rng()));
      else if (rng() % 8 == 0)
         bad.resize(bad.size() - rng() % 9);
      attempt(bad, signature);
   }
   CHECK(tried > 20'000);
   CHECK(ran > 100);
   CHECK(ran < tried);
}

TEST_CASE("pql hardening: random parameter values are answered or refused, never read out of bounds",
          "[graphql][pql][prepared]")
{
   // Every field of the query root, each with a parameter; the values and
   // their offsets are random bytes.
   std::mt19937 rng{4242};
   std::size_t  answered = 0, refused = 0;
   for (int i = 0; i < 30000; ++i)
   {
      prepared            r;
      const std::uint16_t slots[] = {tiny, small_, byte_, ratio, flag, maybe, level, size_, count_, sum};
      const unsigned      fields  = 1 + rng() % 4;
      const unsigned      params  = 1 + rng() % 4;
      for (unsigned p = 0; p < params; ++p)
      {
         const std::uint16_t flags = rng() % 16 == 0 ? static_cast<std::uint16_t>(rng()) : rng() % 4;
         if (flags & DEFAULT)
         {
            char bytes[8];
            for (char& b : bytes)
               b = static_cast<char>(rng() % 4 == 0 ? rng() : rng() % 4);
            r.declare_default(flags & ~DEFAULT, bytes, rng() % 9);
            if (rng() % 8 == 0)
               r.table.back() = static_cast<std::uint16_t>(rng() % 12);
         }
         else
            r.declare(flags, rng() % 32 == 0 ? 1 : 0);
      }
      for (unsigned f = 0; f < fields; ++f)
         r.use(slots[rng() % std::size(slots)], rng() % 16 == 0 ? rng() % 256 : rng() % params);
      const unsigned given = rng() % 16 == 0 ? rng() % 6 : params;
      for (unsigned p = 0; p < given; ++p)
         switch (rng() % 6)
         {
            case 0: r.nothing(); break;
            case 1: r.null(); break;
            case 2: r.raw(rng() % 40); break;
            default:
            {
               char bytes[12];
               for (char& b : bytes)
                  b = static_cast<char>(rng() % 3 == 0 ? rng() : rng() % 5);
               r.give(bytes, rng() % 13);
            }
         }
      std::vector<char> pql = r.pql();
      if (rng() % 16 == 0)
         pql.resize(pql.size() - rng() % std::min<std::size_t>(pql.size(), 8));
      const outcome o = ask_bytes(pql);
      ++(o ? answered : refused);
      if (!o)
         REQUIRE(o.refused[0] != 0);
   }
   CHECK(answered > 300);
   CHECK(refused > 3000);
}
