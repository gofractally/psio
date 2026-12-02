// The C++ service and the Rust service answer the same request with the
// same bytes.
//
// `pc` below is the service of the prepared-query corpus
// (conformance/pql/prepared.json), written again in C++: the same fields in
// the same slots, the same rows, the same texts as the Rust service that
// recorded the corpus (rust/psio/tests/graphql_prepared.rs). This test
//
//   * answers every request of the corpus and requires the recorded answer,
//     byte for byte: data, field errors, and refusals with their reasons;
//   * makes, from every request, the seeded mutants the Rust test makes
//     (`mutants` below is `mutants` there, step for step), answers each
//     under three sets of limits, and requires the digest of the answers
//     the Rust service gave (rust/psio/tests/fixtures/pql_differential.tsv).
//
// A field's signature is a constant of each service's own code, so a
// request is sent to each with that service's signature for the query it
// was made from; everything after the signature is the same bytes.
//
//   PSIO_PQL_DIFF_DUMP=<file> <test>   writes every request and answer, to
//                                      compare with the Rust test's dump

#include <psio/graphql.hpp>
#include <psio/graphql/pql.hpp>
#include <psio/json_value.hpp>
#include <psio/pssz.hpp>
#include <psio/wrappers.hpp>

#include <catch.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pc
{
   namespace gql = psio::graphql;

   enum class Color : std::uint8_t
   {
      RED   = 0,
      GREEN = 1,
   };
   PSIO_REFLECT_ENUM(Color, RED, GREEN)

   struct Filter
   {
      std::uint32_t            min = 0;
      std::vector<std::string> tags;
      std::optional<Color>     color;
   };
   PSIO_REFLECT(Filter, min, tags, color)

   struct Item
   {
      std::uint32_t              id = 0;
      std::string                name;
      Color                      color = Color::RED;
      std::vector<std::string>   tags;
      std::optional<std::string> note;
   };
   PSIO_REFLECT(Item, id, name, color, tags, note)

   inline Item item(std::uint32_t id)
   {
      Item out;
      out.id    = id;
      out.name  = "item " + std::to_string(id);
      out.color = id % 2 == 0 ? Color::GREEN : Color::RED;
      for (std::uint32_t t = 0; t < id % 3; ++t)
         out.tags.push_back("t" + std::to_string(t));
      if (id % 2 == 1)
         out.note = "note " + std::to_string(id);
      return out;
   }

   struct ItemEdge
   {
      Item        node;
      std::string cursor;
   };
   PSIO_REFLECT(ItemEdge, node, cursor)
   struct PageInfo
   {
      bool                       hasPreviousPage = false, hasNextPage = false;
      std::optional<std::string> startCursor, endCursor;
   };
   PSIO_REFLECT(PageInfo, hasPreviousPage, hasNextPage, startCursor, endCursor)
   struct ItemConnection
   {
      std::vector<ItemEdge> edges;
      PageInfo              pageInfo;
      std::vector<Item>     nodes;
   };
   PSIO_REFLECT(ItemConnection, edges, pageInfo, nodes)

   struct State
   {
      std::uint32_t counter = 0;
   };

   inline std::uint32_t saturating_add(std::uint32_t a, std::uint32_t b)
   {
      return a > 0xFFFF'FFFFu - b ? 0xFFFF'FFFFu : a + b;
   }

   struct Query
   {
      const State* state = nullptr;  // not reflected: no slot

      std::string ints(std::uint8_t a, std::int8_t b, std::uint16_t c, std::int16_t d, std::uint32_t e, std::int32_t f,
                       std::uint64_t g, std::int64_t h) const
      {
         return std::to_string(a) + " " + std::to_string(b) + " " + std::to_string(c) + " " + std::to_string(d) + " " +
                std::to_string(e) + " " + std::to_string(f) + " " + std::to_string(g) + " " + std::to_string(h);
      }
      double      floats(float x, double y) const { return static_cast<double>(x) + y; }
      bool        flag(bool on) const { return !on; }
      std::string text(std::string s) const { return "<" + s + ">"; }
      std::string short_(psio::utf8_string<8> s) const { return "[" + s.storage() + "]"; }
      Color       color(Color c) const { return c; }
      std::string opt(std::optional<std::int32_t> n, std::optional<std::string> s, std::optional<Color> c,
                      std::optional<bool> on) const
      {
         return "n=" + (n ? std::to_string(*n) : std::string{"none"}) + " s=" + (s ? "<" + *s + ">" : std::string{"none"}) +
                " c=" + (c ? (*c == Color::RED ? "RED" : "GREEN") : "none") + " on=" +
                (on ? (*on ? "true" : "false") : "none");
      }
      std::uint32_t sum(std::vector<std::uint32_t> values) const
      {
         std::uint32_t total = 0;
         for (const std::uint32_t v : values)
            total += v;
         return total;
      }
      std::string join(std::vector<std::string> words, std::optional<std::string> sep) const
      {
         std::string out;
         for (std::size_t i = 0; i < words.size(); ++i)
            out += (i ? (sep ? *sep : std::string{","}) : std::string{}) + words[i];
         return out;
      }
      std::vector<Item> items(Filter filter) const
      {
         std::vector<Item> out;
         for (std::uint64_t id = filter.min; id < saturating_add(filter.min, 4); ++id)
         {
            Item candidate = pc::item(static_cast<std::uint32_t>(id));
            if (filter.color && *filter.color != candidate.color)
               continue;
            bool all = true;
            for (const auto& tag : filter.tags)
            {
               bool has = false;
               for (const auto& own : candidate.tags)
                  has = has || own == tag;
               all = all && has;
            }
            if (all)
               out.push_back(std::move(candidate));
         }
         return out;
      }
      std::uint32_t filtered(std::optional<Filter> filter) const
      {
         return filter ? filter->min + static_cast<std::uint32_t>(filter->tags.size()) : 0;
      }
      std::int32_t pair(std::int32_t a, std::int32_t b) const
      {
         return static_cast<std::int32_t>(static_cast<std::uint32_t>(a) * 100u + static_cast<std::uint32_t>(b));
      }
      std::optional<Item> item(std::uint32_t id) const { return id < 100 ? std::optional<Item>{pc::item(id)} : std::nullopt; }
      gql::result<Item>   maybe(bool fail) const
      {
         if (fail)
            return gql::fail("it failed");
         return pc::item(7);
      }
      // At most five rows after the cursor `after` (`c<n>`, as Rust's
      // `u32::from_str` reads the number: digits, after one `+` at most).
      ItemConnection page(std::optional<std::uint32_t> first, std::optional<std::string> after) const
      {
         std::uint32_t start = 0;
         if (after && !after->empty() && (*after)[0] == 'c')
         {
            std::string_view digits{*after};
            digits.remove_prefix(1);
            if (!digits.empty() && digits[0] == '+')
               digits.remove_prefix(1);
            std::uint64_t n  = 0;
            bool          ok = !digits.empty();
            for (const char ch : digits)
            {
               ok = ok && ch >= '0' && ch <= '9';
               if (ok)
               {
                  n  = n * 10 + static_cast<std::uint64_t>(ch - '0');
                  ok = n <= 0xFFFF'FFFFu;
               }
            }
            if (ok)
               start = saturating_add(static_cast<std::uint32_t>(n), 1);
         }
         const std::uint32_t wanted = first ? *first : 2;
         const std::uint32_t count  = wanted < 5 ? wanted : 5;
         ItemConnection      out;
         for (std::uint64_t i = start; i < saturating_add(start, count); ++i)
         {
            out.edges.push_back({pc::item(static_cast<std::uint32_t>(i)), "c" + std::to_string(i)});
            out.nodes.push_back(out.edges.back().node);
         }
         out.pageInfo.hasPreviousPage = start > 0;
         out.pageInfo.hasNextPage     = true;
         if (!out.edges.empty())
         {
            out.pageInfo.startCursor = out.edges.front().cursor;
            out.pageInfo.endCursor   = out.edges.back().cursor;
         }
         return out;
      }
      std::uint32_t     count() const { return state ? state->counter : 0; }
      std::vector<Item> rows(std::optional<std::uint16_t> first, std::optional<std::uint8_t> last) const
      {
         std::uint32_t count = first ? *first : last ? *last : 2;
         count               = count < 3 ? count : 3;
         std::vector<Item> out;
         for (std::uint32_t i = 0; i < count; ++i)
            out.push_back(pc::item(i));
         return out;
      }
   };
   PSIO_REFLECT(Query, method(ints, a, b, c, d, e, f, g, h), method(floats, x, y), method(flag, on), method(text, s),
                method(short_, s), method(color, c), method(opt, n, s, c, on), method(sum, values),
                method(join, words, sep), method(items, filter), method(filtered, filter), method(pair, a, b),
                method(item, id), method(maybe, fail), method(page, first, after), method(count),
                method(rows, first, last))

   struct Mutation
   {
      State* state = nullptr;  // not reflected: no slot

      std::uint32_t bump(std::uint32_t by)
      {
         state->counter += by;
         return state->counter;
      }
      std::string rename(std::uint32_t id, std::string name) { return std::to_string(id) + "=" + name; }
   };
   PSIO_REFLECT(Mutation, method(bump, by), method(rename, id, name))
}  // namespace pc

namespace
{
   namespace pql = psio::graphql::pql;
   using svc     = pql::service<pc::Query, pc::Mutation>;

   std::vector<char> read(const std::string& path)
   {
      std::ifstream f(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(f), {}};
   }
   std::vector<std::uint8_t> unhex(std::string_view h)
   {
      auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
      std::vector<std::uint8_t> out;
      for (std::size_t i = 0; i + 1 < h.size(); i += 2)
         out.push_back(static_cast<std::uint8_t>(digit(h[i]) << 4 | digit(h[i + 1])));
      return out;
   }
   template <typename Bytes>
   std::string hex(const Bytes& bytes)
   {
      std::string out;
      for (const auto b : bytes)
      {
         const auto c = static_cast<unsigned char>(b);
         out += "0123456789abcdef"[c >> 4];
         out += "0123456789abcdef"[c & 15];
      }
      return out;
   }
   const psio::json_value& member(const psio::json_value& of, const char* key)
   {
      static const psio::json_value none;
      const auto*                   found = of.find(key);
      return found ? *found : none;
   }
   std::string text_of(const psio::json_value& of, const char* key)
   {
      const auto* text = member(of, key).as_string();
      return text ? *text : std::string{};
   }

   // One request of the corpus: what follows its signature, the signature's
   // difference from that of the query it was made from, and the cost limit
   // of the service that answered it.
   struct base
   {
      std::string               name, query;
      std::vector<std::uint8_t> body;
      std::uint64_t             signature_delta = 0;
      std::optional<std::uint64_t> max_complexity;
      std::vector<std::uint8_t> answer;
   };

   std::uint64_t u64_of(const std::uint8_t* bytes)
   {
      std::uint64_t out = 0;
      std::memcpy(&out, bytes, 8);
      return out;
   }

   // The requests of the corpus, in its order: each call of each query,
   // then the requests no client writes. `signatures`: per query, the
   // signature the Rust service has for it.
   std::vector<base> bases(std::map<std::string, std::uint64_t>& signatures)
   {
      const std::vector<char> text = read(std::string{PSIO_PQL_CONFORMANCE} + "/prepared.json");
      psio::json_value        doc;
      REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, doc).ok());
      std::vector<base> out;
      const auto        add = [&](std::string name, const std::string& query, const psio::json_value& row) {
         base b;
         b.name                               = std::move(name);
         b.query                              = query;
         const std::vector<std::uint8_t> full = unhex(text_of(row, "request"));
         REQUIRE(full.size() >= 8);
         b.signature_delta = u64_of(full.data()) ^ signatures.at(query);
         b.body.assign(full.begin() + 8, full.end());
         b.answer = unhex(text_of(row, "answer"));
         if (const auto* most = member(row, "max_complexity").as_number())
            b.max_complexity = std::stoull(most->text);
         out.push_back(std::move(b));
      };
      for (const auto& query : *member(doc, "queries").as_array())
      {
         const auto* calls = member(query, "calls").as_array();
         if (!calls)
            continue;
         const std::string name = text_of(query, "name");
         signatures[name]        = u64_of(unhex(text_of(query, "signature")).data());
         std::size_t index       = 0;
         for (const auto& call : *calls)
         {
            if (member(call, "request").as_string())
               add(name + " #" + std::to_string(index), name, call);
            ++index;
         }
      }
      for (const auto& row : *member(doc, "requests").as_array())
         add("raw: " + text_of(row, "name"), text_of(row, "query"), row);
      return out;
   }

   // The answer of a fresh service to `body` after `signature`.
   std::vector<char> ask(std::uint64_t signature, const std::vector<std::uint8_t>& body, const pql::limits& lim)
   {
      pc::State         state;
      const pc::Query   query{&state};
      pc::Mutation      mutation{&state};
      // Exactly sized, so that the address sanitizer sees an overrun.
      std::vector<char> request(8 + body.size());
      std::memcpy(request.data(), &signature, 8);
      if (!body.empty())
         std::memcpy(request.data() + 8, body.data(), body.size());
      return svc::answer(query, mutation, request, lim);
   }

   // The signature this service has for the query a request is of: what
   // its scan folds.
   std::uint64_t own_signature(const std::vector<std::uint8_t>& body)
   {
      pql::detail::context c;
      std::vector<char>    out;
      const std::span<const char> pql_bytes{reinterpret_cast<const char*>(body.data()), body.size()};
      pc::State            state;
      if (body.size() > 2 && body[2] == 1)
      {
         pc::Mutation mutation{&state};
         REQUIRE(pql::detail::run<pc::Mutation, true, pc::Mutation>(c, pql_bytes, mutation, nullptr, {}, 1, out));
      }
      else
      {
         const pc::Query query{&state};
         REQUIRE(pql::detail::run<pc::Query, false, const pc::Query>(c, pql_bytes, query, nullptr, {}, 0, out));
      }
      return c.signature;
   }

   struct xorshift
   {
      std::uint64_t state;
      std::uint64_t next()
      {
         state ^= state << 13;
         state ^= state >> 7;
         state ^= state << 17;
         return state;
      }
   };

   constexpr std::size_t MUTANTS = 48;

   // Mutant `j` of `body`, and what to change of its signature. The Rust
   // test's `mutant`, step for step.
   std::vector<std::uint8_t> mutant(xorshift& rng, const std::vector<std::uint8_t>& body, std::size_t j,
                                    std::uint64_t& signature_delta)
   {
      std::vector<std::uint8_t> m = body;
      signature_delta             = 0;
      if (j == 0)
         return m;
      if (j == 1)
      {
         signature_delta = std::uint64_t{1} << (rng.next() % 64);
         return m;
      }
      const std::uint64_t kind = rng.next() % 8;
      const std::size_t   n    = m.size();
      if (n == 0)
         return m;
      if (kind <= 3)
      {
         const std::uint64_t k = 1 + rng.next() % 3;
         for (std::uint64_t i = 0; i < k; ++i)
         {
            const std::size_t pos = static_cast<std::size_t>(rng.next() % n);
            m[pos]                = static_cast<std::uint8_t>(rng.next());
         }
      }
      else if (kind == 4)
      {
         const std::size_t pos = static_cast<std::size_t>(rng.next() % n);
         m[pos]                = static_cast<std::uint8_t>(m[pos] ^ (1u << (rng.next() % 8)));
      }
      else if (kind == 5)
         m.resize(static_cast<std::size_t>(rng.next() % n));
      else if (kind == 6)
      {
         const std::uint64_t k = 1 + rng.next() % 4;
         for (std::uint64_t i = 0; i < k; ++i)
            m.push_back(static_cast<std::uint8_t>(rng.next()));
      }
      else if (n >= 12)
      {
         const std::size_t p = 8 + 2 * static_cast<std::size_t>(rng.next() % ((n - 8) / 2 - 1));
         std::swap(m[p], m[p + 2]);
         std::swap(m[p + 1], m[p + 3]);
      }
      return m;
   }

   struct fnv
   {
      std::uint64_t hash = 0xcbf29ce484222325ull;
      void          byte(std::uint8_t b) { hash = (hash ^ b) * 0x100000001b3ull; }
      void          answer(const std::vector<char>& bytes)
      {
         const auto size = static_cast<std::uint32_t>(bytes.size());
         for (int i = 0; i < 4; ++i)
            byte(static_cast<std::uint8_t>(size >> (8 * i)));
         for (const char b : bytes)
            byte(static_cast<std::uint8_t>(b));
      }
   };
}  // namespace

TEST_CASE("pql differential: the corpus's requests get the recorded answers from the C++ service", "[graphql][pql][differential]")
{
   std::map<std::string, std::uint64_t> theirs, ours;
   const std::vector<base>              all = bases(theirs);
   REQUIRE(all.size() > 60);
   // The first request of each query is a good one: the signature this
   // service has for the query.
   for (const base& b : all)
      if (!ours.contains(b.query) && b.name.rfind("raw: ", 0) != 0)
         ours[b.query] = own_signature(b.body);
   std::size_t data = 0, refused = 0, other = 0;
   for (const base& b : all)
   {
      INFO(b.name);
      REQUIRE(ours.contains(b.query));
      pql::limits lim;
      lim.max_complexity             = b.max_complexity;
      const std::vector<char> answer = ask(ours.at(b.query) ^ b.signature_delta, b.body, lim);
      CHECK(hex(answer) == hex(b.answer));
      REQUIRE(!answer.empty());
      (answer[0] == 0 ? data : answer[0] == 1 ? refused : other) += 1;
   }
   CHECK(data > 40);
   CHECK(refused > 20);
   CHECK(other >= 3);
}

TEST_CASE("pql differential: mutated requests get the answers the Rust service gives", "[graphql][pql][differential]")
{
   std::map<std::string, std::uint64_t> theirs, ours;
   const std::vector<base>              all = bases(theirs);
   for (const base& b : all)
      if (!ours.contains(b.query) && b.name.rfind("raw: ", 0) != 0)
         ours[b.query] = own_signature(b.body);

   pql::limits plain, costed, small;
   costed.max_complexity    = 40;
   small.max_response_bytes = 64;
   const pql::limits* limits[] = {&plain, &costed, &small};

   std::ofstream dump;
   if (const char* path = std::getenv("PSIO_PQL_DIFF_DUMP"))
      dump.open(path, std::ios::binary);

   std::string summary;
   std::size_t total = 0;
   for (std::size_t index = 0; index < all.size(); ++index)
   {
      const base& b = all[index];
      xorshift    rng{0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(index + 1) * 0x100000001b3ull)};
      fnv         digest;
      std::size_t data = 0, refused = 0, other = 0;
      for (std::size_t j = 0; j < MUTANTS; ++j)
      {
         std::uint64_t                   delta = 0;
         const std::vector<std::uint8_t> body  = mutant(rng, b.body, j, delta);
         for (std::size_t l = 0; l < 3; ++l)
         {
            const std::vector<char> answer = ask(ours.at(b.query) ^ b.signature_delta ^ delta, body, *limits[l]);
            REQUIRE(!answer.empty());
            digest.answer(answer);
            (answer[0] == 0 ? data : answer[0] == 1 ? refused : other) += 1;
            ++total;
            if (dump.is_open())
               dump << b.name << " #" << j << " /" << l << '\t' << hex(body) << '\t' << hex(answer) << '\n';
         }
      }
      char line[64];
      std::snprintf(line, sizeof line, "%016llx", static_cast<unsigned long long>(digest.hash));
      summary += b.name + '\t' + std::to_string(data) + '\t' + std::to_string(refused) + '\t' + std::to_string(other) +
                 '\t' + line + '\n';
   }
   CHECK(total > 9000);
   const std::vector<char> recorded = read(std::string{PSIO_PQL_FIXTURES} + "/pql_differential.tsv");
   REQUIRE(!recorded.empty());
   // Line by line, so that a difference names the request it is in.
   std::size_t a = 0, r = 0;
   while (a < summary.size() || r < recorded.size())
   {
      const std::size_t a_end = std::min(summary.find('\n', a), summary.size());
      const std::size_t r_end = std::min(std::string_view{recorded.data(), recorded.size()}.find('\n', r), recorded.size());
      CHECK(summary.substr(a, a_end - a) == std::string(recorded.data() + r, r_end - r));
      a = std::min(a_end + 1, summary.size());
      r = std::min(r_end + 1, recorded.size());
   }
}
