// bench_pql_views — a pql answer from stored rows: the rows decoded first
// (what a service without `psio::graphql::stored` does) against the rows
// answered from as they are (pql.hpp "Stored rows").
//
// A page of 100 rows, each a record of six fields with a list of three
// records in it, under four selections:
//
//   values   the rows already in memory as C++ values (no row is read)
//   decode   each row validated and decoded, then answered from
//   stored   answered from the rows' bytes: psio::graphql::stored<Item>
//   view     ... from psio::pssz_view<Item> over the same bytes
//
//   psio_bench_pql_views
//
// Every timed set is first checked to give the same answer bytes.

#include <psio/graphql/pql.hpp>
#include <psio/graphql/pql_client.hpp>
#include <psio/pssz_view.hpp>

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
   struct Tag
   {
      std::string   label;
      std::uint16_t weight = 0;
   };
   PSIO_REFLECT(Tag, label, weight)

   struct Item
   {
      std::uint64_t              id = 0;
      std::string                name;
      std::string                owner;
      std::vector<Tag>           tags;
      std::uint32_t              count = 0;
      std::optional<std::string> note;
   };
   PSIO_REFLECT(Item, id, name, owner, tags, count, note)

   struct Values
   {
      const std::vector<Item>* rows = nullptr;
      const std::vector<Item>& items() const { return *rows; }
   };
   PSIO_REFLECT(Values, attr(rows, psio::graphql::hidden), method(items))

   struct Rows
   {
      const std::vector<std::vector<char>>* rows = nullptr;

      std::vector<psio::graphql::stored<Item>> items() const
      {
         std::vector<psio::graphql::stored<Item>> out;
         out.reserve(rows->size());
         for (const auto& bytes : *rows)
            out.push_back({std::span<const char>{bytes}});
         return out;
      }
      std::vector<psio::pssz_view<Item>> views() const
      {
         std::vector<psio::pssz_view<Item>> out;
         out.reserve(rows->size());
         for (const auto& bytes : *rows)
            out.push_back(psio::pssz_view<Item>{std::span<const char>{bytes}});
         return out;
      }
      // What a service without stored rows does: decode each one.
      std::vector<Item> decoded() const
      {
         std::vector<Item> out;
         out.reserve(rows->size());
         for (const auto& bytes : *rows)
         {
            if (!psio::validate_pssz<Item>(bytes).ok())
               std::abort();
            out.push_back(psio::from_pssz<Item>(psio::trusted{std::span<const char>{bytes}}));
         }
         return out;
      }
   };
   PSIO_REFLECT(Rows, attr(rows, psio::graphql::hidden), method(items), method(views), method(decoded))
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
      // The best of four more runs of that length.
      for (int run = 0; run < 4; ++run)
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
   using values_api = pql::service<bench::Values>;
   using rows_api   = pql::service<bench::Rows>;

   constexpr std::size_t    page = 100;
   std::vector<bench::Item> items;
   for (std::size_t i = 0; i < page; ++i)
   {
      bench::Item item;
      item.id    = i;
      item.name  = "item number " + std::to_string(i);
      item.owner = "owner" + std::to_string(i % 17);
      for (std::uint16_t t = 0; t < 3; ++t)
         item.tags.push_back({"tag" + std::to_string(t), t});
      item.count = static_cast<std::uint32_t>(i * 3);
      if (i % 2 == 0)
         item.note = "a note about this item";
      items.push_back(std::move(item));
   }
   std::vector<std::vector<char>> stored;
   std::size_t                    stored_bytes = 0;
   for (const auto& item : items)
   {
      stored.push_back(psio::to_pssz(item));
      stored_bytes += stored.back().size();
   }
   const bench::Values values{&items};
   const bench::Rows   rows{&stored};
   const auto          values_schema = values_api::schema();
   const auto          rows_schema   = rows_api::schema();

   struct selection
   {
      const char* name;
      const char* fields;
   };
   const selection selections[] = {
      {"every field (rows copied whole)", "id name owner tags { label weight } count note"},
      {"every field but one", "id name owner tags { label weight } count"},
      {"three fields", "id name count"},
      {"one nested list", "tags { label }"},
   };

   std::printf("%zu rows, %zu stored bytes; ns per answer (ratio to stored)\n\n", page, stored_bytes);
   std::printf("%-32s | %9s %16s %9s %16s | %7s\n", "selection", "values", "decode rows", "stored", "view",
               "bytes");
   for (const auto& s : selections)
   {
      const auto compile = [&](const pql::published_schema& schema, const char* field) {
         auto query = pql::compile(schema, std::string{"{ "} + field + " { " + s.fields + " } }");
         if (!query)
         {
            std::fprintf(stderr, "%s: the query does not compile\n", s.name);
            std::exit(1);
         }
         return std::move(*query).pql;
      };
      const std::vector<char> q_values = compile(values_schema, "items");
      const std::vector<char> q_stored = compile(rows_schema, "items");
      const std::vector<char> q_views  = compile(rows_schema, "views");
      const std::vector<char> q_decode = compile(rows_schema, "decoded");

      std::vector<pql::field_error> errors;
      const auto run = [&](auto&& execute) {
         std::vector<char> out;
         if (execute(out) != nullptr || !errors.empty())
         {
            std::fprintf(stderr, "%s: the query was refused\n", s.name);
            std::exit(1);
         }
         return out;
      };
      const auto from_values = [&](std::vector<char>& out) { return values_api::execute(values, q_values, out, errors); };
      const auto from_stored = [&](std::vector<char>& out) { return rows_api::execute(rows, q_stored, out, errors); };
      const auto from_views  = [&](std::vector<char>& out) { return rows_api::execute(rows, q_views, out, errors); };
      const auto from_decode = [&](std::vector<char>& out) { return rows_api::execute(rows, q_decode, out, errors); };
      const std::vector<char> expected = run(from_values);
      if (run(from_stored) != expected || run(from_views) != expected || run(from_decode) != expected)
      {
         std::fprintf(stderr, "%s: the answers differ\n", s.name);
         return 1;
      }

      std::vector<char> out;
      out.reserve(expected.size() * 2);
      std::size_t sink = 0;
      const auto  time = [&](auto&& execute) {
         return ns_per_call([&] {
            out.clear();
            execute(out);
            sink += out.size();
         });
      };
      const double t_values = time(from_values);
      const double t_decode = time(from_decode);
      const double t_stored = time(from_stored);
      const double t_views  = time(from_views);
      std::printf("%-32s | %9.0f %9.0f (%4.2fx) %9.0f %9.0f (%4.2fx) | %7zu\n", s.name, t_values, t_decode,
                  t_decode / t_stored, t_stored, t_views, t_views / t_stored, expected.size());
      if (sink == 0)
         return 1;
   }
   return 0;
}
