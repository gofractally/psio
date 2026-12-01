// psio/graphql/pql.hpp — what a request must not be able to do, whatever it
// holds: give an argument a value its type does not have, get an answer
// larger than the service allows, or have part of a mutation run before the
// request is refused for what follows.
//
// The requests are built by hand, so that they hold what no client writes.

#include <psio/graphql/pql.hpp>

#include <catch.hpp>

#include <cstdint>
#include <cstring>
#include <optional>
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
                method(names, n))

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
   enum : std::uint16_t { tiny, small_, byte_, ratio, flag, maybe, blob, numbers, rows, names };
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
