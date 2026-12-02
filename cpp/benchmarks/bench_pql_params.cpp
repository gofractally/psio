// bench_pql_params — a request answered from a query with its argument
// values in it (compiled per request) against the same query prepared once,
// its variables parameters whose values each request carries (docs/pql.md 3).
//
// The service's work is the same but for where an argument value is found:
// a parameter is one more look in the offsets of the request's values, at
// the scan and again where the field is run. Expected: within noise.
//
//   psio_bench_pql_params
//
// Every timed pair is first checked to give the same answer bytes. The last
// columns are the client's side of one request: compiling the text with its
// values, against writing the values after a prepared query.

#include <psio/graphql/pql.hpp>
#include <psio/graphql/pql_client.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace bench
{
   struct Item
   {
      std::uint32_t id = 0;
      std::string   name;
      std::string   owner;
      std::uint32_t count = 0;
   };
   PSIO_REFLECT(Item, id, name, owner, count)

   struct Query
   {
      const std::vector<Item>* rows = nullptr;

      std::optional<Item> item(std::uint32_t id) const
      {
         return id < rows->size() ? std::optional<Item>{(*rows)[id]} : std::nullopt;
      }
      std::uint32_t sum(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) const
      {
         return a + b + c + d;
      }
      std::uint32_t length(std::string text, std::optional<std::string> more) const
      {
         return static_cast<std::uint32_t>(text.size() + (more ? more->size() : 0));
      }
      std::vector<Item> page(std::optional<std::int32_t> first, std::optional<std::string> after) const
      {
         std::size_t begin = after ? std::min<std::size_t>(std::strtoul(after->c_str(), nullptr, 10), rows->size()) : 0;
         std::size_t end   = rows->size();
         if (first && *first >= 0 && begin + static_cast<std::size_t>(*first) < end)
            end = begin + static_cast<std::size_t>(*first);
         return {rows->begin() + static_cast<std::ptrdiff_t>(begin), rows->begin() + static_cast<std::ptrdiff_t>(end)};
      }
   };
   PSIO_REFLECT(Query, attr(rows, psio::graphql::hidden), method(item, id), method(sum, a, b, c, d),
                method(length, text, more), method(page, first, after))
}  // namespace bench

namespace
{
   namespace pql = psio::graphql::pql;

   template <typename F>
   double ns_per_call(F&& f)
   {
      using clock = std::chrono::steady_clock;
      std::size_t iterations = 1;
      double      best       = 0;
      for (;;)
      {
         const auto start = clock::now();
         for (std::size_t i = 0; i < iterations; ++i)
            f();
         const double ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
         if (ns > 5e7)
         {
            best = ns / static_cast<double>(iterations);
            break;
         }
         iterations *= 4;
      }
      // The best of eight more runs of that length.
      for (int run = 0; run < 8; ++run)
      {
         const auto start = clock::now();
         for (std::size_t i = 0; i < iterations; ++i)
            f();
         const double ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
         best            = std::min(best, ns / static_cast<double>(iterations));
      }
      return best;
   }
}  // namespace

int main()
{
   using api = pql::service<bench::Query>;

   std::vector<bench::Item> items;
   for (std::uint32_t i = 0; i < 1000; ++i)
      items.push_back({i, "item number " + std::to_string(i), "owner" + std::to_string(i % 17), i * 3});
   const bench::Query root{&items};
   const auto         schema = api::schema();

   struct shape
   {
      const char* name;
      const char* text;
      const char* values;
   };
   const shape shapes[] = {
      {"one row by id", "query($id: Int!) { item(id: $id) { id name owner count } }", R"({"id":700})"},
      {"four integers", "query($a: Int!, $b: Int!, $c: Int!, $d: Int!) { sum(a: $a, b: $b, c: $c, d: $d) }",
       R"({"a":1000,"b":2000,"c":3000,"d":4000})"},
      {"two strings", "query($text: String!, $more: String) { length(text: $text, more: $more) }",
       R"({"text":"a string of some length","more":"and another one"})"},
      {"a page of 20", "query($first: Int = 20, $after: String) { page(first: $first, after: $after) { id name owner count } }",
       R"({"first":20,"after":"500"})"},
      {"a page of 20, cost limit", "query($first: Int = 20, $after: String) { page(first: $first, after: $after) { id name owner count } }",
       R"({"first":20,"after":"500"})"},
   };

   std::printf("ns per request answered (service), and per request made (client)\n\n");
   std::printf("%-26s | %9s %9s %7s | %6s %6s | %9s %9s\n", "query", "inline", "params", "ratio", "bytes", "bytes",
               "compile", "values");
   for (const auto& s : shapes)
   {
      const auto prepared = pql::prepare(schema, s.text);
      const auto inlined  = pql::compile(schema, s.text, {.variables = s.values});
      if (!prepared || !inlined || prepared->parameters.empty() || inlined->pql[3] != 0)
      {
         std::fprintf(stderr, "%s: the query does not compile\n", s.name);
         return 1;
      }
      const auto body = pql::request(schema, *prepared, s.values);
      if (!body)
      {
         std::fprintf(stderr, "%s: %s\n", s.name, body.error().c_str());
         return 1;
      }
      const std::vector<char> with_params = *body;
      const std::vector<char> with_inline = inlined->request().value();
      pql::limits             lim;
      if (std::string_view{s.name}.ends_with("cost limit"))
         lim.max_complexity = 1'000'000;

      const std::vector<char> expected = api::answer(root, with_inline, lim);
      if (expected.empty() || expected[0] != 0 || api::answer(root, with_params, lim) != expected)
      {
         std::fprintf(stderr, "%s: the answers differ\n", s.name);
         return 1;
      }

      std::size_t sink = 0;
      const auto  time = [&](const std::vector<char>& request) {
         return ns_per_call([&] { sink += api::answer(root, request, lim).size(); });
      };
      // Interleaved, twice: the lower of each.
      double t_inline = time(with_inline);
      double t_params = time(with_params);
      t_inline        = std::min(t_inline, time(with_inline));
      t_params        = std::min(t_params, time(with_params));
      const double t_compile = ns_per_call([&] {
         sink += pql::compile(schema, s.text, {.variables = s.values})->pql.size();
      });
      const double t_values = ns_per_call([&] { sink += pql::request(schema, *prepared, s.values)->size(); });
      std::printf("%-26s | %9.1f %9.1f %6.3fx | %6zu %6zu | %9.0f %9.0f\n", s.name, t_inline, t_params,
                  t_params / t_inline, with_inline.size(), with_params.size(), t_compile, t_values);
      if (sink == 0)
         return 1;
   }
   return 0;
}
