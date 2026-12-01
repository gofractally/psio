// psio/graphql/pql.hpp — a compiled query answered in PSSZ, and the same
// protocol as the Rust library.
//
// The requests in rust/psio/tests/fixtures/pql_cpp_requests.tsv were
// compiled by the Rust client against the schema this library publishes for
// the model in graphql_pql_fixture.hpp. This test answers them; the answers
// are pql_cpp_answers.tsv, which the Rust test reads back into GraphQL
// responses and compares with those of its own service
// (rust/psio/tests/graphql_cpp_interop.rs).
//
//   PSIO_WRITE_FIXTURES=1 <test>      rewrites the schema and the answers

// Counts the records answered by copying a stored row (pql.hpp "Stored rows").
#define PSIO_PQL_COUNT_SPLICES 1

#include "graphql_fixture.hpp"
#include "graphql_pql_fixture.hpp"
#include "graphql_service_fixture.hpp"

#include <psio/graphql/pql.hpp>
#include <psio/graphql/pql_client.hpp>

#include <catch.hpp>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace
{
   using svc = psio::graphql::pql::service<rt::Query>;

   std::string fixture(const char* name) { return std::string{PSIO_PQL_FIXTURES} + "/" + name; }
   std::vector<char> read(const std::string& path)
   {
      std::ifstream f(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(f), {}};
   }
   std::vector<char> unhex(std::string_view h)
   {
      std::vector<char> out;
      for (std::size_t i = 0; i + 1 < h.size(); i += 2)
         out.push_back(static_cast<char>(std::stoi(std::string{h.substr(i, 2)}, nullptr, 16)));
      return out;
   }
   std::string hex(std::span<const char> bytes)
   {
      std::string out;
      for (unsigned char c : bytes)
      {
         out += "0123456789abcdef"[c >> 4];
         out += "0123456789abcdef"[c & 15];
      }
      return out;
   }
   std::vector<std::pair<std::string, std::vector<char>>> requests()
   {
      std::vector<std::pair<std::string, std::vector<char>>> out;
      std::ifstream                                          in(fixture("pql_cpp_requests.tsv"));
      for (std::string line; std::getline(in, line);)
      {
         const auto tab = line.find('\t');
         out.emplace_back(line.substr(0, tab), unhex(std::string_view{line}.substr(tab + 1)));
      }
      return out;
   }
   bool writing() { return std::getenv("PSIO_WRITE_FIXTURES") != nullptr; }
}  // namespace

TEST_CASE("pql: the published schema is the recorded one, and reads back", "[graphql][pql]")
{
   const std::vector<char> bytes = svc::schema_bytes();
   if (writing())
      std::ofstream(fixture("pql_cpp_schema.bin"), std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
   CHECK(bytes == read(fixture("pql_cpp_schema.bin")));
   const auto schema = psio::from_pssz<psio::graphql::pql::published_schema>(std::span<const char>{bytes});
   CHECK(schema == svc::schema());
   REQUIRE(schema.objects.size() == 17);
   const auto& query = schema.objects[schema.query];
   CHECK(query.name == "Query");
   // Hidden members keep their slots.
   REQUIRE(query.slots.size() == 7);
   CHECK_FALSE(query.slots[0].has_value());
   CHECK_FALSE(query.slots[1].has_value());
   CHECK(query.slots[6]->name == "balChanges");
   CHECK(query.slots[6]->args.size() == 12);
}

TEST_CASE("pql: the schema the Rust library publishes is read and rewritten byte for byte", "[graphql][pql]")
{
   const std::vector<char> bytes = read(fixture("gql_schema_rtokens.bin"));
   REQUIRE(!bytes.empty());
   const auto schema = psio::from_pssz<psio::graphql::pql::published_schema>(std::span<const char>{bytes});
   CHECK(psio::to_pssz(schema) == bytes);
}

TEST_CASE("pql: requests compiled by the Rust client are answered as recorded", "[graphql][pql]")
{
   const rt::Db    db = rt::make_db();
   const rt::Query root{&db, rt::acct("alice")};
   std::string     answers;
   const auto      all = requests();
   REQUIRE(all.size() == 10);
   for (const auto& [name, body] : all)
   {
      const std::vector<char> answer = svc::answer(root, body);
      INFO(name);
      CHECK(answer.at(0) == 0);
      answers += name + '\t' + hex(answer) + '\n';
   }
   if (writing())
      std::ofstream(fixture("pql_cpp_answers.tsv"), std::ios::binary) << answers;
   const std::vector<char> recorded = read(fixture("pql_cpp_answers.tsv"));
   CHECK(answers == std::string(recorded.begin(), recorded.end()));
}

TEST_CASE("pql: a query for other field definitions is not run", "[graphql][pql]")
{
   const rt::Db    db = rt::make_db();
   const rt::Query root{&db, rt::acct("alice")};
   std::vector<char> body = requests().front().second;
   body[0] = static_cast<char>(body[0] ^ 1);  // the signature
   CHECK(svc::answer(root, body) == std::vector<char>{char{2}});
   CHECK(svc::answer(root, std::vector<char>{1, 2, 3}).at(0) == 1);
}

TEST_CASE("pql: malformed requests are refused or run, and never read out of bounds", "[graphql][pql]")
{
   const rt::Db    db = rt::make_db();
   const rt::Query root{&db, rt::acct("alice")};
   std::mt19937    rng{11};
   std::size_t     tried = 0, answered = 0;
   for (const auto& [name, good] : requests())
   {
      const auto run = [&](std::span<const char> bad) {
         // An exactly sized copy, so that the address sanitizer sees an overrun.
         const std::vector<char> exact(bad.begin(), bad.end());
         const std::vector<char> answer = svc::answer(root, exact);
         REQUIRE(!answer.empty());
         ++tried;
         answered += answer[0] == 0;
      };
      for (std::size_t n = 0; n < good.size(); ++n)
         run({good.data(), n});
      // Past the signature (changing that is the previous test): every bit.
      for (std::size_t i = 8; i < good.size(); ++i)
         for (int bit = 0; bit < 8; ++bit)
         {
            std::vector<char> bad = good;
            bad[i]                = static_cast<char>(bad[i] ^ (1 << bit));
            run(bad);
         }
      for (int i = 0; i < 500; ++i)
      {
         std::vector<char> bad = good;
         for (int k = 1 + static_cast<int>(rng() % 4); k > 0; --k)
            bad[16 + rng() % (bad.size() - 16)] = static_cast<char>(rng());
         run(bad);
      }
   }
   // A change to a field unit no longer has the signature the request
   // carries; a change to an argument's value is another well-formed query.
   CHECK(tried > 9'000);
   CHECK(answered > 0);
   CHECK(answered < tried / 4);
}

TEST_CASE("pql: without a signature, a query is run or refused with a reason", "[graphql][pql]")
{
   const rt::Db    db = rt::make_db();
   const rt::Query root{&db, rt::acct("alice")};
   std::mt19937    rng{5};
   std::size_t     ran = 0, refused = 0;
   for (const auto& [name, body] : requests())
   {
      const std::vector<char> good(body.begin() + 8, body.end());
      for (int i = 0; i < 3000; ++i)
      {
         std::vector<char> bad = good;
         for (int k = 1 + static_cast<int>(rng() % 3); k > 0; --k)
            bad[8 + rng() % (bad.size() - 8)] = static_cast<char>(rng());
         const std::vector<char>                        exact(bad.begin(), bad.end());
         std::vector<char>                              out{'k'};
         std::vector<psio::graphql::pql::field_error>   errors;
         if (const char* why = svc::execute(root, exact, out, errors))
         {
            ++refused;
            CHECK(why[0] != 0);
            CHECK(out == std::vector<char>{'k'});
         }
         else
            ++ran;
      }
   }
   CHECK(ran > 100);
   CHECK(refused > 1000);
}

// ── The library's own GraphQL fixtures, as text and as pql ──────────────
//
// graphql_fixture.hpp and graphql_service_fixture.hpp cover what the tokens
// model does not: views of encoded rows, unions, enums, wide integers, time,
// ids, flattened records, resolvers with arguments of their own, pages over
// an index. For each model the Rust client generated queries from the schema
// published here (pql_cpp_<model>_cases.tsv: the text, and the request it
// compiled). Each is answered twice — by the text engine, as JSON, and as
// pql — and both are recorded (pql_cpp_<model>_results.tsv); the Rust test
// reads the pql answer and requires the text engine's response.
namespace
{
   template <typename Service, typename TextAnswer, typename PqlAnswer>
   void model(const std::string& name, TextAnswer&& as_text, PqlAnswer&& as_pql)
   {
      const std::vector<char> schema = Service::schema_bytes();
      if (writing())
         std::ofstream(fixture(("pql_cpp_" + name + "_schema.bin").c_str()), std::ios::binary)
            .write(schema.data(), static_cast<std::streamsize>(schema.size()));
      CHECK(schema == read(fixture(("pql_cpp_" + name + "_schema.bin").c_str())));

      std::ifstream cases(fixture(("pql_cpp_" + name + "_cases.tsv").c_str()));
      std::string   results;
      std::size_t   count = 0, answered = 0;
      for (std::string line; std::getline(cases, line);)
      {
         const auto              tab  = line.find('\t');
         const std::string       text = line.substr(0, tab);
         const std::vector<char> body = unhex(std::string_view{line}.substr(tab + 1));
         const std::vector<char> answer = as_pql(body);
         REQUIRE(!answer.empty());
         answered += answer[0] == 0;
         results += hex(answer) + '\t' + as_text(text) + '\n';
         ++count;
      }
      if (count == 0)
         return;  // the Rust test has not generated the cases yet
      CHECK(answered == count);
      const std::string path = fixture(("pql_cpp_" + name + "_results.tsv").c_str());
      if (writing())
         std::ofstream(path, std::ios::binary) << results;
      const std::vector<char> recorded = read(path);
      CHECK(results == std::string(recorded.begin(), recorded.end()));
   }
}  // namespace

TEST_CASE("pql: the conformance fixture's queries, as text and as pql", "[graphql][pql]")
{
   const gqlt::Query q = gqlt::make_query();
   gqlt::Mutation    m;
   model<psio::graphql::pql::service<gqlt::Query, gqlt::Mutation>>(
      "gqlt",
      [&](const std::string& text) {
         std::string out;
         gqlt::api::run(q, text, out);
         return out;
      },
      [&](std::span<const char> body) {
         return psio::graphql::pql::service<gqlt::Query, gqlt::Mutation>::answer(q, m, body);
      });
}

TEST_CASE("pql: the service fixture's queries, as text and as pql", "[graphql][pql]")
{
   const gqls::Db db = gqls::make_db();
   using text_api    = psio::graphql::schema<gqls::Query>;
   model<psio::graphql::pql::service<gqls::Query>>(
      "gqls",
      [&](const std::string& text) {
         std::string out;
         text_api::run(gqls::Query{&db}, text, out);
         return out;
      },
      [&](std::span<const char> body) {
         return psio::graphql::pql::service<gqls::Query>::answer(gqls::Query{&db}, body);
      });
}

// ── Tuples, maps, sets and ids ──────────────────────────────────────────
//
// The Rust test (graphql_shapes.rs) has this model too. Its client compiled
// the texts in pql_cpp_shapes_cases.tsv against the schema published here
// (a tuple of several types, and so an entry of a map, is the object
// `Tuple_<A>_<B>` in both). Each is answered as pql and by the text engine
// (pql_cpp_shapes_results.tsv); the Rust service must give the same answer
// bytes, which read as the text engine's response.
TEST_CASE("pql: tuples, maps, sets and ids, as text and as pql", "[graphql][pql]")
{
   using api      = psio::graphql::pql::service<shp::Query>;
   using text_api = psio::graphql::schema<shp::Query>;
   const shp::Query root = shp::make_query();

   const std::vector<char> bytes = api::schema_bytes();
   if (writing())
      std::ofstream(fixture("pql_cpp_shapes_schema.bin"), std::ios::binary)
         .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
   CHECK(bytes == read(fixture("pql_cpp_shapes_schema.bin")));

   namespace pql = psio::graphql::pql;
   const auto schema = api::schema();
   const auto found  = std::find_if(schema.objects.begin(), schema.objects.end(),
                                    [](const auto& o) { return o.name == "Shapes"; });
   REQUIRE(found != schema.objects.end());
   const auto& slots = found->slots;
   REQUIRE(slots.size() == 16);
   // An id is the leaf `ID`, a string on the wire, whatever the member is.
   for (std::size_t i : {0u, 1u, 2u})
   {
      REQUIRE(slots[i].has_value());
      const auto* leaf = std::get_if<pql::leaf_type>(&slots[i]->type.value);
      REQUIRE(leaf != nullptr);
      CHECK(leaf->name == "ID");
      CHECK(leaf->wire == schema.string);
   }
   REQUIRE(slots[3].has_value());
   CHECK(std::holds_alternative<pql::option_of>(slots[3]->type.value));
   // A tuple of one type, a map of one type and a set are lists.
   for (std::size_t i : {4u, 5u, 6u, 8u, 9u, 10u, 11u})
   {
      REQUIRE(slots[i].has_value());
      CHECK(std::holds_alternative<pql::list_of>(slots[i]->type.value));
   }
   // A tuple of several types is an object with the fields `_0`, `_1`, …,
   // named as the text engine names it; a map is a list of them.
   const auto tuple_of = [&](const pql::field_type& type) -> const pql::object_type* {
      const auto* object = std::get_if<pql::object_ref>(&type.value);
      return object ? &schema.objects[object->index] : nullptr;
   };
   const auto fields_of = [](const pql::object_type& object) {
      std::string out;
      for (const auto& slot : object.slots)
         out += (slot ? slot->name : std::string{"-"}) + " ";
      return out;
   };
   for (std::size_t i : {12u, 13u, 14u, 15u})
      REQUIRE(slots[i].has_value());
   {
      const auto* entry = tuple_of(slots[12]->type);
      REQUIRE(entry != nullptr);
      CHECK(entry->name == "Tuple_Int_String");
      CHECK(fields_of(*entry) == "_0 _1 ");
      CHECK(std::holds_alternative<pql::leaf_type>(entry->slots[0]->type.value));

      const auto* counts = std::get_if<pql::list_of>(&slots[13]->type.value);
      REQUIRE(counts != nullptr);
      REQUIRE(tuple_of(*counts->type) != nullptr);
      CHECK(tuple_of(*counts->type)->name == "Tuple_String_Int");

      const auto* tagged = std::get_if<pql::list_of>(&slots[14]->type.value);
      REQUIRE(tagged != nullptr);
      REQUIRE(tuple_of(*tagged->type) != nullptr);
      CHECK(tuple_of(*tagged->type)->name == "Tuple_Int_Tag");
      CHECK(std::holds_alternative<pql::object_ref>(tuple_of(*tagged->type)->slots[1]->type.value));

      const auto* mixed = std::get_if<pql::option_of>(&slots[15]->type.value);
      REQUIRE(mixed != nullptr);
      REQUIRE(tuple_of(*mixed->type) != nullptr);
      CHECK(tuple_of(*mixed->type)->name == "Tuple_String_OptionalInt_TagList");
      CHECK(fields_of(*tuple_of(*mixed->type)) == "_0 _1 _2 ");
      CHECK(std::holds_alternative<pql::option_of>(tuple_of(*mixed->type)->slots[1]->type.value));
      CHECK(std::holds_alternative<pql::list_of>(tuple_of(*mixed->type)->slots[2]->type.value));
   }

   std::ifstream cases(fixture("pql_cpp_shapes_cases.tsv"));
   std::string   results;
   std::size_t   count = 0, as_pql = 0;
   for (std::string line; std::getline(cases, line);)
   {
      const auto        tab     = line.find('\t');
      const std::string text    = line.substr(0, tab);
      const std::string request = line.substr(tab + 1);
      // Every case is a request: there is no field here that pql does not serve.
      const std::vector<char> reply = api::answer(root, unhex(request));
      INFO(text);
      REQUIRE(!reply.empty());
      CHECK(reply[0] == 0);
      as_pql += reply[0] == 0;
      std::string json;
      text_api::run(root, text, json);
      results += hex(reply) + '\t' + json + '\n';
      ++count;
   }
   if (count == 0)
      return;  // the Rust test has not written the cases yet
   CHECK(count == 96);
   CHECK(as_pql == count);
   const std::string path = fixture("pql_cpp_shapes_results.tsv");
   if (writing())
      std::ofstream(path, std::ios::binary) << results;
   const std::vector<char> recorded = read(path);
   CHECK(results == std::string(recorded.begin(), recorded.end()));
}

// ── A tuple's field errors ──────────────────────────────────────────────
//
// The Rust test has the same model (graphql_shapes.rs, `errors_in_tuples`)
// and requires of its own client and service the request and the answer
// recorded here for each text (pql_cpp_tuple_errors.tsv), and the same paths.
namespace terr
{
   namespace gql = psio::graphql;
   using maybe   = gql::result<std::uint32_t>;

   struct Query
   {
      // A tuple of one type: a list, an element that fails is null there.
      std::tuple<maybe, maybe, maybe> trio() const { return {maybe{1}, maybe{gql::fail("no second")}, maybe{3}}; }
      // A tuple of several types: an object.
      std::tuple<std::uint32_t, gql::result<std::string>> entry() const
      {
         return {5, gql::result<std::string>{gql::fail("no text")}};
      }
      std::vector<std::pair<std::string, maybe>> rows() const
      {
         return {{"a", maybe{1}}, {"b", maybe{gql::fail("no b")}}};
      }
      // A list of tuples of one type: an index for the tuple, one for the element.
      std::vector<std::tuple<maybe, maybe>> grid() const
      {
         std::vector<std::tuple<maybe, maybe>> out;
         out.emplace_back(maybe{1}, maybe{2});
         out.emplace_back(maybe{gql::fail("no cell")}, maybe{4});
         return out;
      }
      // A field that cannot be null fails: the nearest nullable position is null.
      std::optional<std::tuple<std::uint32_t, double>> soft() const
      {
         return std::tuple<std::uint32_t, double>{1, std::numeric_limits<double>::quiet_NaN()};
      }
      std::tuple<std::uint32_t, double> hard() const { return {1, std::numeric_limits<double>::quiet_NaN()}; }
      std::vector<std::optional<std::tuple<std::string, double>>> softs() const
      {
         return {std::tuple<std::string, double>{"ok", 1.5},
                 std::tuple<std::string, double>{"bad", std::numeric_limits<double>::infinity()}};
      }
   };
   PSIO_REFLECT(Query, method(trio), method(entry), method(rows), method(grid), method(soft), method(hard),
                method(softs))
}  // namespace terr

TEST_CASE("pql: field errors in tuples: paths, nulls and the answer bytes", "[graphql][pql]")
{
   namespace pql = psio::graphql::pql;
   using api     = pql::service<terr::Query>;
   const terr::Query root;
   const auto        schema = api::schema();
   constexpr std::uint32_t I = pql::INDEX;

   struct outcome
   {
      std::vector<pql::field_error> errors;
      std::string                   answer;  // the whole answer, hex
      std::string                   json;    // read by the client
   };
   std::string recorded;
   const auto  run = [&](std::string_view text) {
      const auto query = pql::compile(schema, text);
      REQUIRE(query.has_value());
      outcome           out;
      std::vector<char> data;
      REQUIRE(api::execute(root, query->pql, data, out.errors) == nullptr);
      const std::vector<char> request = query->request();
      const std::vector<char> answer  = api::answer(root, request);
      REQUIRE(!answer.empty());
      CHECK(answer[0] == 0);
      out.answer = hex(answer);
      recorded += std::string{text} + '\t' + hex(request) + '\t' + out.answer + '\n';
      const auto json = pql::read_answer(schema, *query, answer);
      REQUIRE(json.has_value());
      out.json = *json;
      return out;
   };
   using errors = std::vector<pql::field_error>;

   // The types: an element that can fail is nullable.
   {
      const auto& slots = schema.objects[schema.query].slots;
      REQUIRE(slots.size() == 7);
      const auto* trio = std::get_if<pql::list_of>(&slots[0]->type.value);
      REQUIRE(trio != nullptr);
      CHECK(std::holds_alternative<pql::option_of>(trio->type->value));
      const auto* entry = std::get_if<pql::object_ref>(&slots[1]->type.value);
      REQUIRE(entry != nullptr);
      CHECK(schema.objects[entry->index].name == "Tuple_Int_OptionalString");
      const auto* soft = std::get_if<pql::option_of>(&slots[4]->type.value);
      REQUIRE(soft != nullptr);
      const auto* soft_tuple = std::get_if<pql::object_ref>(&soft->type->value);
      REQUIRE(soft_tuple != nullptr);
      CHECK(schema.objects[soft_tuple->index].name == "Tuple_Int_Float");
   }

   // An element of a tuple that is a list: its index is in the path.
   {
      const auto r = run("{ trio }");
      CHECK(r.errors == errors{{"no second", {0, I | 1}}});
      CHECK(r.json == R"({"data":{"trio":[1,null,3]},"errors":[{"message":"no second","locations":[{"line":1,"column":3}],"path":["trio",1]}]})");
      CHECK(r.answer == "001c00000004000000040000000c0000001000000010000000010000000300000004000000"
                        "0800000008000000110000006e6f207365636f6e640000000001000080");
   }
   {
      const auto r = run("{ grid }");
      CHECK(r.errors == errors{{"no cell", {0, I | 1, I | 0}}});
      CHECK(r.json == R"({"data":{"grid":[[1,2],[null,4]]},"errors":[{"message":"no cell","locations":[{"line":1,"column":3}],"path":["grid",1,0]}]})");
   }
   // A field of a tuple that is an object: its unit, as any field's.
   {
      const auto r = run("{ entry { _0 _1 __typename } }");
      CHECK(r.errors == errors{{"no text", {0, 3}}});
      CHECK(r.json ==
            R"({"data":{"entry":{"_0":5,"_1":null,"__typename":"Tuple_Int_OptionalString"}},"errors":[{"message":"no text","locations":[{"line":1,"column":14}],"path":["entry","_1"]}]})");
   }
   // ... absent and last, it is pruned from the record.
   {
      const auto r = run("{ entry { _0 _1 } }");
      CHECK(r.errors == errors{{"no text", {0, 3}}});
      CHECK(r.json == R"({"data":{"entry":{"_0":5,"_1":null}},"errors":[{"message":"no text","locations":[{"line":1,"column":14}],"path":["entry","_1"]}]})");
   }
   // An entry in a list: the index, then the field.
   {
      const auto r = run("{ rows { _0 _1 } }");
      CHECK(r.errors == errors{{"no b", {0, I | 1, 3}}});
      CHECK(r.json ==
            R"({"data":{"rows":[{"_0":"a","_1":1},{"_0":"b","_1":null}]},"errors":[{"message":"no b","locations":[{"line":1,"column":13}],"path":["rows",1,"_1"]}]})");
   }
   // A field that cannot be null: the tuple above it is null when it can be...
   {
      const auto r = run("{ soft { _0 _1 } entry { _0 } }");
      REQUIRE(r.errors.size() == 1);
      CHECK(r.errors[0].path == std::vector<std::uint32_t>{0, 3});
      CHECK(r.errors[0].message.starts_with("Cannot represent value"));
      CHECK(r.json.starts_with(R"({"data":{"soft":null,"entry":{"_0":5}},"errors":[)"));
   }
   {
      const auto r = run("{ softs { _0 _1 } }");
      REQUIRE(r.errors.size() == 1);
      CHECK(r.errors[0].path == std::vector<std::uint32_t>{0, I | 1, 3});
      CHECK(r.json.starts_with(R"({"data":{"softs":[{"_0":"ok","_1":1.5},null]},"errors":[)"));
   }
   // ... and with nothing nullable above it, `data` is.
   {
      const auto r = run("{ entry { _0 } hard { _0 _1 } }");
      REQUIRE(r.errors.size() == 1);
      CHECK(r.errors[0].path == std::vector<std::uint32_t>{3, 6});
      CHECK(r.json.starts_with(R"({"data":null,"errors":[)"));
   }

   {
      const std::string path = fixture("pql_cpp_tuple_errors.tsv");
      if (writing())
         std::ofstream(path, std::ios::binary) << recorded;
      const std::vector<char> on_disk = read(path);
      CHECK(recorded == std::string(on_disk.begin(), on_disk.end()));
   }

   // What the scan refuses: a tuple that is an object needs a selection, has
   // only its own fields, and takes no arguments.
   const auto refused = [&](std::vector<std::uint16_t> units) {
      std::vector<char> query{'p', 1, 0, 0, static_cast<char>(units.size()), 0, 0, 0};
      for (const std::uint16_t u : units)
      {
         query.push_back(static_cast<char>(u & 0xFF));
         query.push_back(static_cast<char>(u >> 8));
      }
      std::vector<char>             out;
      std::vector<pql::field_error> errs;
      const char*                   why = api::execute(root, query, out, errs);
      CHECK(out.empty() == (why != nullptr));
      return std::string{why ? why : ""};
   };
   CHECK(refused({1 | pql::SET, 1, 0}) == "");
   CHECK(refused({1 | pql::SET, 1, pql::TYPENAME}) == "");
   CHECK(refused({1}) == "an object without a selection set");
   CHECK(refused({1 | pql::SET, 1, 2}) == "no such field");
   CHECK(refused({1 | pql::SET, 2, 0 | pql::SET, 0}) == "a selection set on a value that has no fields");
   CHECK(refused({1 | pql::SET, 2, 0 | pql::ARGS, 0x8000}) == "arguments on a field that takes none");
   CHECK(refused({0 | pql::SET, 1, 0}) == "a selection set on a value that has no fields");
}

TEST_CASE("pql: a cost limit is opt-in, and refuses a query before it runs", "[graphql][pql]")
{
   const rt::Db    db = rt::make_db();
   const rt::Query root{&db, rt::acct("alice")};
   // "userBalances": one field, a connection; its `nodes` list has no page
   // size of its own, so it is assumed to hold default_list_size items of
   // five fields each: 1 + 1 + 10 * 5.
   const auto all = requests();
   const auto found = std::find_if(all.begin(), all.end(), [](const auto& r) { return r.first == "userBalances"; });
   REQUIRE(found != all.end());
   const std::vector<char> pql(found->second.begin() + 8, found->second.end());
   const auto run = [&](psio::graphql::pql::limits lim) {
      std::vector<char>                            out;
      std::vector<psio::graphql::pql::field_error> errors;
      const char* why = svc::execute(root, pql, out, errors, lim);
      return why ? std::string{why} : std::string{};
   };
   CHECK(run({}) == "");  // no limit: nothing is estimated
   CHECK(run({.max_complexity = 52}) == "");
   CHECK(run({.max_complexity = 51}) == "the query costs more than this service allows");
   CHECK(run({.max_complexity = 12, .default_list_size = 2}) == "");
   CHECK(run({.max_complexity = 11, .default_list_size = 2}) == "the query costs more than this service allows");
}

// ── Stored rows ─────────────────────────────────────────────────────────
//
// vw::Decoded resolves to values, vw::Stored to the same values' PSSZ bytes
// (psio::graphql::stored<T>) and vw::Viewed to views of those bytes. The
// last two decode nothing: they copy the selected fields from the rows, and
// a record that is selected whole is copied in one piece.
namespace
{
   namespace pql = psio::graphql::pql;
   using decoded_api = pql::service<vw::Decoded>;
   using stored_api  = pql::service<vw::Stored>;
   using viewed_api  = pql::service<vw::Viewed>;

   // Queries generated from a published schema: any fields in any order,
   // with aliases, repeats and `__typename`; and every field of a type in
   // order (what a stored record is), as it is and disturbed in one place.
   struct query_gen
   {
      const pql::published_schema& schema;
      std::mt19937                 rng;
      int                          aliases = 0;

      std::uint32_t pick(std::uint32_t n) { return std::uniform_int_distribution<std::uint32_t>{0, n - 1}(rng); }
      static const pql::object_ref* object_of(const pql::field_type& t)
      {
         if (const auto* o = std::get_if<pql::object_ref>(&t.value))
            return o;
         if (const auto* o = std::get_if<pql::option_of>(&t.value))
            return object_of(*o->type);
         if (const auto* l = std::get_if<pql::list_of>(&t.value))
            return object_of(*l->type);
         return nullptr;
      }
      std::string alias() { return "a" + std::to_string(++aliases) + ": "; }
      std::string field(const pql::field& f, bool aliased)
      {
         std::string out = aliased ? alias() : std::string{};
         out += f.name;
         for (std::size_t a = 0; a < f.args.size(); ++a)
            out += (a ? ", " : "(") + f.args[a].name + ": " + std::to_string(pick(12)) +
                   (a + 1 == f.args.size() ? ")" : "");
         if (const auto* o = object_of(f.type))
         {
            static constexpr int below[] = {0, 0, 0, 1, 2, 2};
            out += set(o->index, below[pick(6)]);
         }
         return out;
      }
      // mode 0: every field, in order; 1: that, disturbed; 2: any fields.
      std::string set(std::uint32_t object, int mode)
      {
         const auto&              slots = schema.objects[object].slots;
         std::vector<std::string> parts;
         std::vector<bool>        used(slots.size() + 1);
         const auto add = [&](std::size_t slot, bool may_alias) {
            const bool aliased = used[slot] || (may_alias && pick(4) == 0);
            used[slot]         = true;
            if (slot == slots.size())
               parts.push_back((aliased ? alias() : std::string{}) + "__typename");
            else
               parts.push_back(field(*slots[slot], aliased));
         };
         const auto any = [&] {
            for (;;)
            {
               const std::size_t slot = pick(static_cast<std::uint32_t>(slots.size() + 1));
               if (slot == slots.size() || slots[slot])
                  return slot;
            }
         };
         if (mode < 2)
         {
            for (std::size_t slot = 0; slot < slots.size(); ++slot)
               if (slots[slot])
                  add(slot, mode == 0);  // an alias changes no byte of the answer
            if (mode == 1)
               switch (parts.size() < 2 ? 2 + pick(3) : pick(5))
               {
                  case 0: std::swap(parts[pick(static_cast<std::uint32_t>(parts.size()))], parts.back()); break;
                  case 1: parts.erase(parts.begin() + pick(static_cast<std::uint32_t>(parts.size()))); break;
                  case 2: add(slots.size(), false); break;
                  case 3:
                     add(slots.size(), false);
                     std::rotate(parts.begin(), parts.end() - 1, parts.end());
                     break;
                  default: add(any(), false); break;
               }
         }
         else
            for (std::uint32_t n = 1 + pick(static_cast<std::uint32_t>(slots.size() + 2)); n > 0; --n)
               add(any(), true);
         std::string out = " {";
         for (const auto& part : parts)
            out += " " + part;
         return out + " }";
      }
   };

   struct view_model
   {
      vw::Data              data  = vw::make_data();
      vw::Bytes             bytes = vw::make_bytes(data);
      pql::published_schema schema = decoded_api::schema();

      vw::Decoded decoded() const { return {&data}; }
      vw::Stored  stored() const { return {&bytes}; }
      pql::compiled_query compile(std::string_view text) const
      {
         auto query = pql::compile(schema, text);
         INFO(text);
         REQUIRE(query.has_value());
         return std::move(*query);
      }
   };

   // Values a C++ record can hold and a text cannot say.
   vw::Data awkward_data()
   {
      vw::Data d          = vw::make_data();
      d.rows[3].ratio     = std::numeric_limits<double>::quiet_NaN();
      d.rows[6].name      = "not text \xFF";
      d.rows[7].labels    = {"fine", "\xC0\x80"};
      d.items[6].name     = "not text \xFF";
      d.items[7].tags[0].label = "\xFF";
      d.readings[5].value = std::numeric_limits<double>::infinity();
      d.readings[7].holes = {std::string{"\x80"}};
      return d;
   }

   bool contains(std::span<const char> haystack, std::span<const char> needle)
   {
      return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) != haystack.end();
   }

   const char* const item_fields = "id name owner tags { label weight } count main { label weight } numbers "
                                   "best { label weight } note rev";
   const char* const reading_fields = "at value by kind ok holes groups { label weight }";
   const char* const row_fields = "id name small tags { label weight } numbers main { label weight } ratio flag "
                                  "owner blob labels note extra { label weight } rev";
}  // namespace

TEST_CASE("pql: stored rows answer as their decoded values do", "[graphql][pql][views]")
{
   view_model m;
   m.data  = awkward_data();
   m.bytes = vw::make_bytes(m.data);
   // One schema: a view of a row is published as the row's type.
   CHECK(stored_api::schema_bytes() == decoded_api::schema_bytes());
   CHECK(viewed_api::schema_bytes() == decoded_api::schema_bytes());
   const vw::Viewed viewed{&m.bytes};

   const vw::Decoded decoded = m.decoded();
   const vw::Stored  stored  = m.stored();
   query_gen         gen{m.schema, std::mt19937{20260112}};
   std::size_t       with_errors = 0, whole_rows = 0;
   for (int i = 0; i < 4000; ++i)
   {
      const std::string text = gen.set(m.schema.query, 2);
      INFO(text);
      const auto              query   = m.compile(text);
      const std::vector<char> request = query.request();
      const std::vector<char> from_values = decoded_api::answer(decoded, request);
      pql::spliced_records                = 0;
      const std::vector<char> from_rows   = stored_api::answer(stored, request);
      const std::size_t copied = pql::spliced_records;
      whole_rows += copied;
      REQUIRE(!from_values.empty());
      CHECK(from_values[0] == 0);
      REQUIRE(hex(from_rows) == hex(from_values));
      // ... through views of the rows as well, with as many copies.
      pql::spliced_records = 0;
      REQUIRE(viewed_api::answer(viewed, request) == from_values);
      CHECK(pql::spliced_records == copied);

      // ... and so do the data alone, and the field errors with their paths.
      std::vector<char>             data_v, data_r;
      std::vector<pql::field_error> errors_v, errors_r;
      REQUIRE(decoded_api::execute(decoded, query.pql, data_v, errors_v) == nullptr);
      REQUIRE(stored_api::execute(stored, query.pql, data_r, errors_r) == nullptr);
      CHECK(data_r == data_v);
      CHECK(errors_r == errors_v);
      with_errors += !errors_v.empty();
      if (i % 16 == 0)
      {
         const auto json = pql::read_answer(m.schema, query, from_rows);
         REQUIRE(json.has_value());
      }
   }
   CHECK(with_errors > 100);
   CHECK(whole_rows > 1000);

   // The texts of the Rust test (rust/psio/tests/graphql_views.rs).
   for (const std::string text : {
           std::string{"{ rows { "} + row_fields + " } }",
           std::string{"{ rows { name id } }"},
           std::string{"{ rows { note extra { weight } } }"},
           std::string{"{ rows { tags { weight } numbers ratio } }"},
           std::string{"{ rows { main { label } shout(times: 2) small } }"},
           std::string{"{ a: row(at: 3) { "} + row_fields + " } b: row(at: 99) { id } c: row(at: 0) { extra { label } note } }",
           std::string{"{ rows { __typename id main { __typename weight } } }"},
           std::string{"{ tag { label weight } }"},
           std::string{"{ tag { weight } }"},
           std::string{"{ items { "} + item_fields + " } readings { " + reading_fields + " } }",
        })
   {
      INFO(text);
      const auto              query   = m.compile(text);
      const std::vector<char> request = query.request();
      const std::vector<char> from_values = decoded_api::answer(decoded, request);
      const std::vector<char> from_rows   = stored_api::answer(stored, request);
      CHECK(hex(from_rows) == hex(from_values));
      const auto json_v = pql::read_answer(m.schema, query, from_values);
      const auto json_r = pql::read_answer(m.schema, query, from_rows);
      REQUIRE(json_v.has_value());
      REQUIRE(json_r.has_value());
      CHECK(*json_r == *json_v);
      // The text engine reads a stored row through its view.
      std::string text_v, text_r;
      psio::graphql::schema<vw::Decoded>::run(decoded, text, text_v);
      psio::graphql::schema<vw::Stored>::run(stored, text, text_r);
      CHECK(text_r == text_v);
      CHECK(text_r.starts_with(R"({"data":)"));
   }
   {
      const auto query = m.compile("{ tag { label weight } }");
      const auto json  = pql::read_answer(m.schema, query, stored_api::answer(stored, query.request()));
      REQUIRE(json.has_value());
      CHECK(*json == R"({"data":{"tag":{"label":"later","weight":9}}})");
   }
   {
      // A float without a text is a field error, from a row as from a value.
      const auto query = m.compile("{ row(at: 3) { id ratio } rows { id } }");
      const auto json  = pql::read_answer(m.schema, query, stored_api::answer(stored, query.request()));
      REQUIRE(json.has_value());
      CHECK(json->starts_with(R"({"data":{"row":null,"rows":[{"id":1000},)"));
      CHECK(json->find("Cannot represent value") != std::string::npos);
   }
}

TEST_CASE("pql: a record selected whole is the stored row, copied", "[graphql][pql][views]")
{
   const view_model  m;
   const vw::Decoded decoded = m.decoded();
   const vw::Stored  stored  = m.stored();
   struct outcome
   {
      std::vector<char> data;
      std::size_t       copied = 0;
   };
   const auto run = [&](const std::string& text) {
      INFO(text);
      const auto                    query = m.compile(text);
      outcome                       out;
      std::vector<pql::field_error> errors;
      pql::spliced_records = 0;
      REQUIRE(stored_api::execute(stored, query.pql, out.data, errors) == nullptr);
      out.copied = pql::spliced_records;
      CHECK(errors.empty());
      std::vector<char> from_values;
      pql::spliced_records = 0;
      REQUIRE(decoded_api::execute(decoded, query.pql, from_values, errors) == nullptr);
      CHECK(pql::spliced_records == 0);  // values are written, never copied
      CHECK(hex(out.data) == hex(from_values));
      return out;
   };
   const std::string item    = item_fields;
   const std::string reading = reading_fields;

   // Every field, in order: one copy of the row, whatever is inside it.
   for (std::uint32_t at = 0; at < m.bytes.items.size(); ++at)
   {
      const auto r = run("{ item(at: " + std::to_string(at) + ") { " + item + " } }");
      CHECK(r.copied == 1);
      CHECK(contains(r.data, m.bytes.items[at]));
   }
   CHECK(run("{ items { " + item + " } }").copied == m.bytes.items.size());
   // ... with leaves that are looked at first (a float, an enum, a custom
   // scalar, a bool, text).
   {
      const auto r = run("{ reading(at: 5) { " + reading + " } }");
      CHECK(r.copied == 1);
      CHECK(contains(r.data, m.bytes.readings[5]));
   }
   // An alias changes the response's keys, not its bytes.
   CHECK(run("{ x: item(at: 2) { a: id b: name owner tags { c: label weight } count main { label weight } "
             "numbers best { label weight } note z: rev } }")
            .copied == 1);

   // Not the whole record: its fields are copied one by one — and a record
   // inside it that is selected whole is still one copy.
   const std::size_t tags = m.data.items[2].tags.size();
   REQUIRE(tags == 3);
   REQUIRE(!m.data.items[2].best.has_value());
   // ... a field is missing,
   CHECK(run("{ item(at: 2) { id name owner tags { label weight } count main { label weight } numbers "
             "best { label weight } note } }")
            .copied == tags + 1);
   // ... the order is another,
   CHECK(run("{ item(at: 2) { name id owner tags { label weight } count main { label weight } numbers "
             "best { label weight } note rev } }")
            .copied == tags + 1);
   // ... `__typename` is not a stored field,
   CHECK(run("{ item(at: 2) { " + item + " __typename } }").copied == tags + 1);
   CHECK(run("{ item(at: 2) { __typename " + item + " } }").copied == tags + 1);
   // ... a field is there twice,
   CHECK(run("{ item(at: 2) { " + item + " again: id } }").copied == tags + 1);
   // ... a record inside is not whole (the other one still is).
   CHECK(run("{ item(at: 2) { id name owner tags { weight label } count main { label weight } numbers "
             "best { label weight } note rev } }")
            .copied == 1);
   CHECK(run("{ item(at: 2) { id name owner tags { label } count main { label } numbers best { label } note rev } }")
            .copied == 0);
   CHECK(run("{ item(at: 2) { id name } }").copied == 0);

   // A type with a computed field is never one copy (the Rust library's
   // rule for `complex`); the records in it are.
   {
      REQUIRE(m.data.rows[6].tags.empty());
      REQUIRE(m.data.rows[6].extra.has_value());
      const auto r = run(std::string{"{ row(at: 6) { "} + row_fields + " } }");
      CHECK(r.copied == 2);  // main, extra
   }

   // A row a later version of the type wrote has a field the query does not
   // select: it is not copied, and the answer has what was asked for.
   {
      const auto r = run("{ tag { label weight } }");
      CHECK(r.copied == 0);
      CHECK(!contains(r.data, m.bytes.tag_v2));
   }

   // The static side: which types can be one copy at all.
   namespace d = pql::detail;
   static_assert(d::stored_width<vw::Tag>() == 4);
   static_assert(d::stored_width<vw::Item>() == 4);
   static_assert(d::stored_width<vw::Reading>() == 4);
   static_assert(d::stored_width<vw::Row>() == 0);             // a method
   static_assert(d::stored_width<gqlt::Item>() == 0);          // methods, tuples, a variant
   static_assert(d::stored_width<shp::Shapes>() == 0);         // ids, tuples, maps
}

TEST_CASE("pql: a value without a text in a stored row is a field error, not a copy", "[graphql][pql][views]")
{
   view_model m;
   m.data  = awkward_data();
   m.bytes = vw::make_bytes(m.data);
   const vw::Decoded decoded = m.decoded();
   const vw::Stored  stored  = m.stored();
   const auto same = [&](const std::string& text, std::size_t copied, std::size_t failed) {
      INFO(text);
      const auto                    query = m.compile(text);
      std::vector<char>             data_v, data_r;
      std::vector<pql::field_error> errors_v, errors_r;
      REQUIRE(decoded_api::execute(decoded, query.pql, data_v, errors_v) == nullptr);
      pql::spliced_records = 0;
      REQUIRE(stored_api::execute(stored, query.pql, data_r, errors_r) == nullptr);
      CHECK(pql::spliced_records == copied);
      CHECK(hex(data_r) == hex(data_v));
      CHECK(errors_r == errors_v);
      CHECK(errors_r.size() == failed);
   };
   // A string that is not UTF-8: the item is null, and was not copied.
   same(std::string{"{ item(at: 6) { "} + item_fields + " } }", 0, 1);
   // ... in a record of the row: nothing above it can be null but the item.
   same(std::string{"{ item(at: 7) { "} + item_fields + " } }", 0, 1);
   // A float that is not finite.
   same(std::string{"{ reading(at: 5) { "} + reading_fields + " } }", 0, 1);
   // An element that can be null is: the rest of the row is written.
   same(std::string{"{ reading(at: 7) { "} + reading_fields + " } }", 0, 1);
   // The rows beside them are copied.
   same(std::string{"{ item(at: 5) { "} + item_fields + " } reading(at: 4) { " + reading_fields + " } }", 2, 0);
   // Text that is not ASCII and is UTF-8 is looked at and copied.
   REQUIRE(m.data.items[4].name.find("\xC3\xA9") != std::string::npos);
   same(std::string{"{ item(at: 4) { "} + item_fields + " } }", 1, 0);
}

TEST_CASE("pql: damaged stored rows are refused or answered, and never read out of bounds", "[graphql][pql][views]")
{
   view_model   m;
   const auto   whole_item    = m.compile(std::string{"{ item(at: 5) { "} + item_fields + " } }");
   const auto   part_item     = m.compile("{ item(at: 5) { name tags { label } note best { weight } numbers } }");
   const auto   whole_reading = m.compile(std::string{"{ reading(at: 8) { "} + reading_fields + " } }");
   const auto   part_reading  = m.compile("{ reading(at: 8) { kind holes groups { weight } by } }");
   const auto   whole_row     = m.compile(std::string{"{ row(at: 6) { "} + row_fields + " } }");
   const auto   part_row      = m.compile("{ row(at: 6) { name tags { label } note labels extra { label } blob } }");
   const auto   method_row    = m.compile("{ row(at: 6) { id shout(times: 2) } }");
   const auto   list_rows     = m.compile("{ rows { id name } items { id } readings { at } }");
   std::uint64_t seed = 0x1234'5678'9abc'def1ull;
   std::size_t   refused = 0, answered = 0, valid = 0, invalid_whole_answered = 0;

   // One damaged row: every query over it gives an answer or the refusal
   // of a stored row; and when the bytes are still a value of the type,
   // the answer that value gives.
   const std::vector<char> good_item = m.bytes.items[5], good_reading = m.bytes.readings[8],
                           good_row = m.bytes.rows[6];
   const auto check = [&](const pql::compiled_query& query, bool is_valid, bool whole, bool decodes) {
      std::vector<char>             data_r;
      std::vector<pql::field_error> errors_r;
      const char* why = stored_api::execute(m.stored(), query.pql, data_r, errors_r);
      if (why)
      {
         CHECK(std::string_view{why} == "a stored row is not a value of its type");
         CHECK(data_r.empty());
         ++refused;
      }
      else
         ++answered;
      if (is_valid)
      {
         std::vector<char>             data_v;
         std::vector<pql::field_error> errors_v;
         REQUIRE(decoded_api::execute(m.decoded(), query.pql, data_v, errors_v) == nullptr);
         REQUIRE(why == nullptr);
         CHECK(hex(data_r) == hex(data_v));
         CHECK(errors_r == errors_v);
      }
      else
      {
         // What decodes the row cannot answer.
         if (decodes)
            CHECK(why != nullptr);
         // ... nor is a row that is not one answered in full: it is refused
         // where it is damaged, unless a field before that had no text.
         invalid_whole_answered += whole && why == nullptr && errors_r.empty();
      }
   };
   const auto damage = [&](std::vector<char> bad) {
      seed ^= seed << 13;
      seed ^= seed >> 7;
      seed ^= seed << 17;
      const std::size_t at = seed % bad.size();
      bad[at] = static_cast<char>(bad[at] ^ (1 << ((seed >> 32) % 8)));
      if (seed % 5 == 0)
         bad.resize(at);
      else if (seed % 7 == 0)
         bad[(seed >> 16) % bad.size()] = static_cast<char>(seed >> 40);
      return bad;
   };
   for (int i = 0; i < 6000; ++i)
   {
      {
         m.bytes.items[5]    = damage(good_item);
         const bool is_valid = psio::validate_pssz<vw::Item>(m.bytes.items[5]).ok();
         if (is_valid)
            m.data.items[5] = psio::from_pssz<vw::Item>(psio::trusted{std::span<const char>{m.bytes.items[5]}});
         valid += is_valid;
         check(whole_item, is_valid, true, false);
         check(part_item, is_valid, false, false);
      }
      {
         m.bytes.readings[8] = damage(good_reading);
         const bool is_valid = psio::validate_pssz<vw::Reading>(m.bytes.readings[8]).ok();
         if (is_valid)
            m.data.readings[8] =
               psio::from_pssz<vw::Reading>(psio::trusted{std::span<const char>{m.bytes.readings[8]}});
         valid += is_valid;
         check(whole_reading, is_valid, true, false);
         check(part_reading, is_valid, false, false);
      }
      {
         m.bytes.rows[6]     = damage(good_row);
         const bool is_valid = psio::validate_pssz<vw::Row>(m.bytes.rows[6]).ok();
         if (is_valid)
            m.data.rows[6] = psio::from_pssz<vw::Row>(psio::trusted{std::span<const char>{m.bytes.rows[6]}});
         valid += is_valid;
         check(whole_row, is_valid, true, false);
         check(part_row, is_valid, false, false);
         check(method_row, is_valid, false, true);
      }
      check(list_rows, false, false, false);
   }
   INFO("refused " << refused << ", answered " << answered << ", still valid " << valid
                   << ", not valid and answered whole " << invalid_whole_answered);
   CHECK(refused > 2000);
   CHECK(answered > 2000);
   CHECK(valid > 500);
   CHECK(invalid_whole_answered == 0);

   // No bytes, and every prefix of a row.
   std::size_t cut_refused = 0;
   for (std::size_t size = 0; size < good_item.size(); ++size)
   {
      m.bytes.items[5].assign(good_item.begin(), good_item.begin() + static_cast<std::ptrdiff_t>(size));
      std::vector<char>             data;
      std::vector<pql::field_error> errors;
      const char* why = stored_api::execute(m.stored(), whole_item.pql, data, errors);
      // (A row cut inside its last string is a row with a shorter string.)
      const bool is_valid = psio::validate_pssz<vw::Item>(m.bytes.items[5]).ok();
      CHECK((why == nullptr) == is_valid);
      cut_refused += why != nullptr;
      // The envelope says so.
      const std::vector<char> answer = stored_api::answer(m.stored(), whole_item.request());
      REQUIRE(!answer.empty());
      CHECK(answer[0] == (is_valid ? 0 : 1));
      if (!is_valid)
         CHECK(std::string_view{answer.data() + 1, answer.size() - 1} == "a stored row is not a value of its type");
   }
   CHECK(cut_refused + 8 > good_item.size());
}
