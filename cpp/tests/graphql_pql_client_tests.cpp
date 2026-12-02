// psio/graphql/pql_client.hpp — the pql client: GraphQL text compiled
// against a published schema's bytes, and the answer read back as the
// GraphQL response.
//
// The acceptance test is three recorded corpora. For every case the request
// compiled here must be the recorded request, byte for byte, and the
// recorded answer must read as the recorded response, character for
// character:
//
//   conformance/pql/{schema.bin,cases.json}        the shared conformance set
//   fixtures/gql_schema_rtokens.bin,
//            pql_rust_rtokens.json                 a Rust service's schema
//   fixtures/pql_cpp_<m>_{schema.bin,cases.tsv,
//            results.tsv}, m = gqlt, gqls          the C++ fixture models
//
// Then robustness: damaged answers, damaged schemas and garbage query text
// are errors, never a crash (run under -fsanitize=address,undefined).

#include <psio/graphql/pql_client.hpp>
#include <psio/json_value.hpp>
#include <psio/name.hpp>

#include <catch.hpp>

#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

namespace
{
   namespace pql = psio::graphql::pql;
   using psio::pssz_ir::CustomHandlers;

   std::string fixture(const std::string& name) { return std::string{PSIO_PQL_FIXTURES} + "/" + name; }
   std::string conformance(const std::string& name) { return std::string{PSIO_PQL_CONFORMANCE} + "/" + name; }

   std::vector<char> read(const std::string& path)
   {
      std::ifstream f(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(f), {}};
   }
   std::vector<char> unhex(std::string_view h)
   {
      auto digit = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
      std::vector<char> out;
      for (std::size_t i = 0; i + 1 < h.size(); i += 2)
         out.push_back(static_cast<char>(digit(h[i]) << 4 | digit(h[i + 1])));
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

   pql::published_schema schema_from(const std::string& path)
   {
      const std::vector<char> bytes = read(path);
      REQUIRE(!bytes.empty());
      auto schema = pql::read_schema(bytes);
      REQUIRE(schema.has_value());
      return std::move(*schema);
   }

   struct recorded
   {
      std::string name, text, variables;
      bool        compiles = true;
      std::string request, answer;  // hex
      std::string response;
   };

   std::vector<recorded> json_cases(const std::string& path)
   {
      const std::vector<char> text = read(path);
      psio::json_value        doc;
      REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, doc).ok());
      const auto* array = doc.as_array();
      REQUIRE(array);
      std::vector<recorded> out;
      for (const auto& item : *array)
      {
         auto string = [&](const char* key) -> std::string
         {
            const auto* member = item.find(key);
            return member && member->as_string() ? *member->as_string() : std::string{};
         };
         recorded c;
         c.name      = string("name");
         c.text      = string("text");
         c.variables = string("variables");
         if (const auto* compiles = item.find("compiles"); compiles && compiles->as_bool())
            c.compiles = *compiles->as_bool();
         c.request  = string("request");
         c.answer   = string("answer");
         c.response = string("response");
         out.push_back(std::move(c));
      }
      return out;
   }

   std::vector<recorded> tsv_cases(const std::string& model)
   {
      std::vector<recorded> out;
      std::ifstream         cases(fixture("pql_cpp_" + model + "_cases.tsv"));
      std::ifstream         results(fixture("pql_cpp_" + model + "_results.tsv"));
      for (std::string a, b; std::getline(cases, a) && std::getline(results, b);)
      {
         const auto ta = a.find('\t');
         const auto tb = b.find('\t');
         REQUIRE(ta != std::string::npos);
         REQUIRE(tb != std::string::npos);
         recorded c;
         c.text     = a.substr(0, ta);
         c.name     = c.text;
         c.request  = a.substr(ta + 1);
         c.answer   = b.substr(0, tb);
         c.response = b.substr(tb + 1);
         out.push_back(std::move(c));
      }
      return out;
   }

   std::uint64_t u64_le(std::span<const char> bytes)
   {
      std::uint64_t v = 0;
      for (int i = 0; i < 8; ++i)
         v |= std::uint64_t{static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)])} << (8 * i);
      return v;
   }
   void put_u64_le(std::uint64_t v, std::vector<char>& out)
   {
      for (int i = 0; i < 8; ++i)
         out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
   }
   bool decimal(std::string_view text, std::uint64_t& out)
   {
      const auto res = std::from_chars(text.data(), text.data() + text.size(), out);
      return !text.empty() && res.ec == std::errc{} && res.ptr == text.data() + text.size();
   }

   // The Rust service's AccountNumber: a u64 on the wire, a name in text.
   CustomHandlers rtokens_handlers()
   {
      CustomHandlers          handlers;
      CustomHandlers::Handler h;
      h.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
      {
         if (bytes.size() != 8)
            return psio::codec_fail("AccountNumber: not its wire form", 0, "pssz");
         text += psio::number_to_name(u64_le(bytes));
         return psio::codec_ok();
      };
      h.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
      {
         const std::uint64_t value = psio::name_to_number(text);
         if (!value)
            return psio::codec_fail("AccountNumber: not a name", 0, "pssz");
         put_u64_le(value, out);
         return psio::codec_ok();
      };
      handlers.add("AccountNumber", std::move(h));
      return handlers;
   }

   // The C++ fixture models: gqlt::AccountName (an extensible record of one
   // u64: a one-byte header, then the value; `acct-<n>`) and
   // gqls::AccountNumber (8 bytes; `a<n>`).
   CustomHandlers cpp_model_handlers()
   {
      CustomHandlers          handlers;
      CustomHandlers::Handler name;
      name.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
      {
         if (bytes.size() != 9 || bytes[0] != 8)
            return psio::codec_fail("AccountName: not its wire form", 0, "pssz");
         text += "acct-" + std::to_string(u64_le(bytes.subspan(1)));
         return psio::codec_ok();
      };
      name.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
      {
         std::uint64_t value = 0;
         if (!text.starts_with("acct-") || !decimal(text.substr(5), value))
            return psio::codec_fail("AccountName", 0, "pssz");
         out.push_back(8);
         put_u64_le(value, out);
         return psio::codec_ok();
      };
      handlers.add("AccountName", std::move(name));
      CustomHandlers::Handler number;
      number.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
      {
         if (bytes.size() != 8)
            return psio::codec_fail("AccountNumber: not its wire form", 0, "pssz");
         text += "a" + std::to_string(u64_le(bytes));
         return psio::codec_ok();
      };
      number.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
      {
         std::uint64_t value = 0;
         if (!text.starts_with("a") || !decimal(text.substr(1), value))
            return psio::codec_fail("AccountNumber", 0, "pssz");
         put_u64_le(value, out);
         return psio::codec_ok();
      };
      handlers.add("AccountNumber", std::move(number));
      return handlers;
   }

   struct corpus
   {
      std::string           name;
      pql::published_schema schema;
      std::vector<recorded> cases;
      CustomHandlers        handlers;
   };
   std::vector<corpus> corpora()
   {
      std::vector<corpus> out;
      out.push_back({"conformance", schema_from(conformance("schema.bin")), json_cases(conformance("cases.json")),
                     CustomHandlers{}});
      // Queries with parameters: every kind of argument, written and through
      // a variable, and the values a client refuses.
      out.push_back({"parameters", schema_from(conformance("schema.bin")),
                     json_cases(conformance("parameters.json")), CustomHandlers{}});
      out.push_back({"rtokens", schema_from(fixture("gql_schema_rtokens.bin")),
                     json_cases(fixture("pql_rust_rtokens.json")), rtokens_handlers()});
      for (const char* model : {"gqlt", "gqls"})
         out.push_back({model, schema_from(fixture(std::string{"pql_cpp_"} + model + "_schema.bin")),
                        tsv_cases(model), cpp_model_handlers()});
      return out;
   }

   // Every case of a corpus: the request compiled is the recorded one and
   // the recorded answer reads as the recorded response. Returns how many
   // cases were checked.
   std::size_t check(const corpus& c, std::size_t& rejected)
   {
      std::size_t passed = 0;
      for (const recorded& r : c.cases)
      {
         INFO(c.name << ": " << r.name << ": " << r.text);
         pql::compile_options options;
         options.variables = r.variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(c.schema, r.text, options);
         if (!r.compiles)
         {
            CHECK(!query.has_value());
            if (!query)
            {
               CHECK(!query.error().message.empty());
               ++rejected;
            }
            continue;
         }
         if (!query)
            FAIL_CHECK("does not compile: " << query.error().to_string());
         if (!query)
            continue;
         const std::string request = hex(query->request());
         CHECK(request == r.request);
         const auto response = pql::read_answer(c.schema, *query, unhex(r.answer), {&c.handlers, false});
         if (!response)
            FAIL_CHECK("the answer is not read: " << response.error());
         if (!response)
            continue;
         CHECK(*response == r.response);
         if (request == r.request && *response == r.response)
            ++passed;
      }
      return passed;
   }
}  // namespace

TEST_CASE("pql client: the conformance corpus", "[graphql][pql][client]")
{
   const corpus c{"conformance", schema_from(conformance("schema.bin")), json_cases(conformance("cases.json")),
                  CustomHandlers{}};
   std::size_t  rejected = 0;
   const auto   passed   = check(c, rejected);
   std::size_t  compile = 0, refuse = 0;
   for (const auto& r : c.cases)
      ++(r.compiles ? compile : refuse);
   REQUIRE(compile >= 21);
   REQUIRE(refuse >= 12);
   CHECK(passed == compile);
   CHECK(rejected == refuse);
}

TEST_CASE("pql client: a Rust service's schema (rtokens)", "[graphql][pql][client]")
{
   const corpus c{"rtokens", schema_from(fixture("gql_schema_rtokens.bin")),
                  json_cases(fixture("pql_rust_rtokens.json")), rtokens_handlers()};
   std::size_t  rejected = 0;
   REQUIRE(c.cases.size() >= 10);
   CHECK(check(c, rejected) == c.cases.size());
}

TEST_CASE("pql client: the C++ fixture models", "[graphql][pql][client]")
{
   for (const char* model : {"gqlt", "gqls"})
   {
      const corpus c{model, schema_from(fixture(std::string{"pql_cpp_"} + model + "_schema.bin")),
                     tsv_cases(model), cpp_model_handlers()};
      std::size_t  rejected = 0;
      // 150 generated queries, then those with arguments (with_arguments in the Rust test).
      REQUIRE(c.cases.size() == (std::string_view{model} == "gqlt" ? 193u : 164u));
      CHECK(check(c, rejected) == c.cases.size());
   }
}

TEST_CASE("pql client: what a compilation says and keeps", "[graphql][pql][client]")
{
   const auto schema = schema_from(conformance("schema.bin"));

   // The reasons are the reference client's, with the place in the text.
   auto why = [&](std::string_view text, pql::compile_options options = {})
   {
      const auto q = pql::compile(schema, text, options);
      return q ? std::string{"compiled"} : q.error().to_string();
   };
   CHECK(why("{ nope }") == "Cannot query field \"nope\" on type \"Query\". (line 1, column 3)");
   CHECK(why("{\n  item { id } }") == "Argument \"id\" of field \"item\" is required. (line 2, column 3)");
   CHECK(why("{ item(id: 1) }") == "Field \"item\" needs a selection of subfields. (line 1, column 3)");
   CHECK(why("{ item(id: 1) { id { x } } }") == "Field \"id\" has no subfields to select. (line 1, column 17)");
   CHECK(why("{ item(id: 4294967296) { id } }") ==
         "Argument \"id\" of field \"item\" has an invalid value: 4294967296 (line 1, column 3)");
   CHECK(why("{ item(id: 1, id: 2) { id } }") == "Argument \"id\" is given twice. (line 1, column 3)");
   CHECK(why("{ item(id: 1, x: 2) { id } }") == "Unknown argument \"x\" on field \"item\". (line 1, column 3)");
   CHECK(why("{ item(id: $v) { id } }") == "Variable \"$v\" is not defined. (line 1, column 3)");
   CHECK(why("query($id: Int!) { item(id: $id) { id } }") == "Variable \"$id\" is required. (line 1, column 7)");
   CHECK(why("subscription { count }") == "Subscriptions are not supported. (line 1, column 1)");
   CHECK(why("{ a: item(id: 1) { id } a: item(id: 2) { id } }") ==
         "Fields \"a\" conflict: they select different fields or arguments. (line 1, column 25)");
   CHECK(why("{ search(text: \"x\") { id } }") ==
         "Field \"id\" cannot be selected on the union \"SearchResult\": select it in a fragment on a member "
         "type. (line 1, column 23)");
   CHECK(why("{ search(text: \"x\") { ... on Query { count } } }") ==
         "\"Query\" is not a member of the union \"SearchResult\". (line 1, column 23)");
   CHECK(why("{ count @nope }") == "Unknown directive \"@nope\". (line 1, column 9)");
   CHECK(why("{ count @skip }") == "Directive \"@skip\" needs the argument \"if\". (line 1, column 9)");
   CHECK(why("{ count @skip(if: 1) }") == "Directive \"@skip\" needs a Boolean \"if\". (line 1, column 9)");
   CHECK(why("{ count @skip(if: true) }") == "Nothing is selected on \"Query\". (line 1, column 1)");
   CHECK(why("{ ...F }") == "Unknown fragment \"F\". (line 1, column 3)");
   CHECK(why("{ ...F } fragment F on Query { ...F }") == "Fragment \"F\" spreads itself. (line 1, column 32)");
   CHECK(why("{ ...F } fragment F on Item { id }") ==
         "Fragment \"F\" is on \"Item\" and cannot be spread on \"Query\". (line 1, column 3)");
   CHECK(why("{ ... on Item { id } }") == "A fragment on \"Item\" cannot be spread on \"Query\". (line 1, column 3)");
   CHECK(why("{ __schema { types { name } } }") ==
         "\"__schema\" is answered from the schema, not by the service (see introspection). (line 1, column 3)");
   CHECK(why("{ __typename(a: 1) }") ==
         "\"__typename\" takes no arguments and has no subfields. (line 1, column 3)");
   CHECK(why("query A { count } query B { count }") ==
         "The document has no operation to run, or several and no name. (line 1, column 1)");
   CHECK(why("query A { count } query B { count }", {.operation_name = "C"}) ==
         "The document has no operation to run, or several and no name. (line 1, column 1)");
   CHECK(why("query A { count } query B { count }", {.operation_name = "B"}) == "compiled");
   CHECK(why("{ count }", {.variables = "[1]"}) != "compiled");
   CHECK(why("{ count }", {.variables = "null"}) == "compiled");
   CHECK(why("{ count }", {.variables = "{\"unused\": [1, {\"a\": 1.5e300}]}"}) == "compiled");

   // The operation is chosen by name; the two compile to different pql.
   {
      const auto a = pql::compile(schema, "query A { count } mutation B { bump(by: 2) }", {.operation_name = "A"});
      const auto b = pql::compile(schema, "query A { count } mutation B { bump(by: 2) }", {.operation_name = "B"});
      REQUIRE(a.has_value());
      REQUIRE(b.has_value());
      CHECK(a->pql[2] == 0);
      CHECK(b->pql[2] == 1);
   }

   // Keys, units and positions: one per field, in query order; a column
   // counts characters, a line ends at \n, \r or \r\n.
   {
      const auto q = pql::compile(schema, "{ # \xC3\xA9\xC3\xA9\r\n  a: item(id: 1) {\r    n: name } \xEF\xBB\xBF b: count }");
      REQUIRE(q.has_value());
      CHECK(q->keys == std::vector<std::string>{"a", "n", "b"});
      REQUIRE(q->units.size() == 3);
      REQUIRE(q->positions.size() == 3);
      CHECK(q->positions[0] == pql::position{2, 3});
      CHECK(q->positions[1] == pql::position{3, 5});
      CHECK(q->positions[2] == pql::position{3, 17});  // a byte order mark is one column
      CHECK(q->request().size() == q->pql.size() + 8);
   }

   // A variable is the value written in its place: the same request.
   {
      const auto literal = pql::compile(schema, "{ items(filter: {min: 300, tags: [\"a\"], color: RED}) { id } }");
      const auto given   = pql::compile(schema, "query($f: Filter!) { items(filter: $f) { id } }",
                                        {.variables = R"({"f":{"tags":["a"],"color":"RED","min":300}})"});
      const auto inner   = pql::compile(schema, "query($m: Int, $t: String = \"a\") { items(filter: {min: $m, tags: [$t], color: RED}) { id } }",
                                        {.variables = R"({"m":300})"});
      REQUIRE(literal.has_value());
      REQUIRE(given.has_value());
      REQUIRE(inner.has_value());
      CHECK(hex(literal->pql) == hex(given->pql));
      CHECK(hex(literal->pql) == hex(inner->pql));
      CHECK(literal->signature == given->signature);
   }
   // A float written for the variables is the float of the literal.
   {
      const auto literal = pql::compile(schema, "{ scale(by: 100.0) }");
      const auto given   = pql::compile(schema, "query($by: Float) { scale(by: $by) }", {.variables = R"({"by":1e2})"});
      REQUIRE(literal.has_value());
      REQUIRE(given.has_value());
      CHECK(hex(literal->pql) == hex(given->pql));
   }
}

TEST_CASE("pql client: numbers of the variables as the reference writes them", "[graphql][pql][client]")
{
   using psio::graphql::pql::client_detail::float_text;
   CHECK(float_text(0.0) == "0.0");
   CHECK(float_text(-0.0) == "-0.0");
   CHECK(float_text(100.0) == "100.0");
   CHECK(float_text(1.5) == "1.5");
   CHECK(float_text(-2.5) == "-2.5");
   CHECK(float_text(1e15) == "1000000000000000.0");
   CHECK(float_text(1e16) == "1e16");
   CHECK(float_text(1.5e300) == "1.5e300");
   CHECK(float_text(1e-5) == "0.00001");
   CHECK(float_text(1.234e-5) == "0.00001234");
   CHECK(float_text(1e-6) == "1e-6");
   CHECK(float_text(1.25e-7) == "1.25e-7");
   CHECK(float_text(1234.5678) == "1234.5678");
   CHECK(float_text(0.1) == "0.1");
   CHECK(float_text(1.2345678901234567e29) == "1.2345678901234568e29");
}

TEST_CASE("pql client: answers that are not answers", "[graphql][pql][client]")
{
   const auto schema = schema_from(conformance("schema.bin"));
   const auto query  = pql::compile(schema, "{ count }");
   REQUIRE(query.has_value());
   auto read_bytes = [&](std::string_view bytes)
   { return pql::read_answer(schema, *query, std::span<const char>{bytes.data(), bytes.size()}); };
   using namespace std::string_view_literals;
   CHECK(!read_bytes(""sv).has_value());
   CHECK(!read_bytes("\x03"sv).has_value());
   CHECK(!read_bytes("\x00\x01"sv).has_value());
   CHECK(!read_bytes("\x00\xFF\xFF\xFF\xFF"sv).has_value());
   CHECK(!read_bytes("\x01\xFF"sv).has_value());
   CHECK(read_bytes("\x01no \"such\" thing\n"sv).value_or("") ==
         "{\"errors\":[{\"message\":\"no \\\"such\\\" thing\\n\"}]}");
   CHECK(read_bytes("\x02"sv).value_or("") ==
         "{\"errors\":[{\"message\":\"the query was compiled for other definitions of the fields it uses\"}]}");
   CHECK(pql::request_error("a\x01\x7f") == "{\"errors\":[{\"message\":\"a\\u0001\x7f\"}]}");
}

TEST_CASE("pql client: damaged answers are errors, not crashes", "[graphql][pql][client][robust]")
{
   std::mt19937 rng(20261201);
   std::size_t  read_ok = 0, refused = 0;
   for (const corpus& c : corpora())
   {
      std::size_t n = 0;
      for (const recorded& r : c.cases)
      {
         if (!r.compiles)
            continue;
         // Every case of the small corpora, every fifth of the large ones.
         if (c.cases.size() > 50 && n++ % 5 != 0)
            continue;
         pql::compile_options options;
         options.variables = r.variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(c.schema, r.text, options);
         REQUIRE(query.has_value());
         const std::vector<char> answer = unhex(r.answer);
         auto                    attempt = [&](std::span<const char> bytes)
         {
            const auto out = pql::read_answer(c.schema, *query, bytes, {&c.handlers, false});
            const auto too = pql::read_answer(c.schema, *query, bytes, {nullptr, true});
            (void)too;
            ++(out ? read_ok : refused);
            if (out)
               CHECK(out->starts_with("{"));
            else
               CHECK(!out.error().empty());
         };
         // Truncations: on the heap, so that a read past the end is seen.
         for (std::size_t len = 0; len < answer.size(); len += answer.size() > 600 ? 7 : 1)
         {
            const std::vector<char> cut(answer.begin(), answer.begin() + static_cast<std::ptrdiff_t>(len));
            attempt(cut);
         }
         // Byte mutations.
         for (int i = 0; i < 96 && !answer.empty(); ++i)
         {
            std::vector<char> damaged = answer;
            const int         edits   = 1 + static_cast<int>(rng() % 3);
            for (int e = 0; e < edits; ++e)
            {
               const std::size_t at = rng() % damaged.size();
               switch (rng() % 4)
               {
                  case 0: damaged[at] = static_cast<char>(rng()); break;
                  case 1: damaged[at] = static_cast<char>(damaged[at] ^ (1 << (rng() % 8))); break;
                  case 2: damaged[at] = static_cast<char>(0xFF); break;
                  default: damaged[at] = 0; break;
               }
            }
            attempt(damaged);
         }
         // The answer of another query.
         attempt(unhex(c.cases[rng() % c.cases.size()].answer));
      }
   }
   CHECK(refused > 0);
   CHECK(read_ok > 0);
}

TEST_CASE("pql client: garbage query text is an error, not a crash", "[graphql][pql][client][robust]")
{
   const auto        all = corpora();
   const corpus&     c   = all.front();
   std::mt19937      rng(7);
   std::size_t       compiled = 0, refused = 0;
   auto              attempt  = [&](const pql::published_schema& schema, std::string_view text,
                      std::string_view variables = {})
   {
      const auto q = pql::compile(schema, text, {.variables = variables});
      ++(q ? compiled : refused);
      if (q)
      {
         CHECK(q->keys.size() == q->units.size());
         CHECK(q->keys.size() == q->positions.size());
         CHECK(q->pql.size() >= 8);
      }
      else
         CHECK(!q.error().message.empty());
      return q.has_value();
   };

   // Random bytes.
   for (int i = 0; i < 400; ++i)
   {
      std::string text(rng() % 64, '\0');
      for (char& ch : text)
         ch = static_cast<char>(rng());
      attempt(c.schema, text);
      attempt(c.schema, "{ " + text + " }");
   }
   // Token soup from the language and the schema's names.
   {
      std::vector<std::string> words = {"{", "}", "(", ")", "[", "]", ":", "$", "@", "!", "=", "...", "on",
                                        "query", "mutation", "fragment", "subscription", "skip", "include",
                                        "if", "true", "false", "null", "1", "-0", "255", "256", "1.5", "1e400",
                                        "\"s\"", "\"\"\"b\"\"\"", "__typename", "__schema", "$v", "F", "RED",
                                        "18446744073709551616", "-9223372036854775809", "#c\n", ","};
      for (const auto& object : c.schema.objects)
      {
         words.push_back(object.name);
         for (const auto& slot : object.slots)
            if (slot)
            {
               words.push_back(slot->name);
               for (const auto& a : slot->args)
                  words.push_back(a.name);
            }
      }
      for (int i = 0; i < 3000; ++i)
      {
         std::string text = rng() % 2 ? "{ " : "";
         for (std::size_t n = rng() % 40; n > 0; --n)
            text += words[rng() % words.size()] + " ";
         attempt(c.schema, text, rng() % 4 ? "" : R"({"v":true,"F":[1,{"a":null}]})");
      }
   }
   // Recorded texts, damaged; against their own schema and another one.
   for (const corpus& k : all)
   {
      std::size_t n = 0;
      for (const recorded& r : k.cases)
      {
         if (k.cases.size() > 50 && n++ % 6 != 0)
            continue;
         for (int i = 0; i < 40; ++i)
         {
            std::string text = r.text;
            if (text.empty())
               continue;
            for (int e = 1 + static_cast<int>(rng() % 3); e > 0; --e)
            {
               const std::size_t at = rng() % text.size();
               switch (rng() % 4)
               {
                  case 0: text.erase(at, 1 + rng() % 4); break;
                  case 1: text.insert(at, 1, "{}()[]:$@!\"., x1-"[rng() % 18]); break;
                  case 2: text[at] = static_cast<char>(rng()); break;
                  default: text.insert(at, text.substr(rng() % text.size(), rng() % 12)); break;
               }
               if (text.empty())
                  break;
            }
            attempt(k.schema, text, r.variables);
            attempt(c.schema, text, r.variables);
         }
      }
   }

   // Nesting: the parser's 64, the compiler's 32, and far beyond either.
   auto repeat = [](std::string_view piece, std::size_t n)
   {
      std::string out;
      for (std::size_t i = 0; i < n; ++i)
         out += piece;
      return out;
   };
   for (const std::size_t depth : {std::size_t{31}, std::size_t{32}, std::size_t{33}, std::size_t{64},
                                   std::size_t{65}, std::size_t{1000}, std::size_t{100000}})
   {
      attempt(c.schema, repeat("{ item(id: 1) ", depth) + "{ id }" + repeat(" }", depth));
      attempt(c.schema, repeat("{ a ", depth));
      attempt(c.schema, repeat("{ ... ", depth) + "{ count }" + repeat(" }", depth));
      attempt(c.schema, "{ items(filter: " + repeat("[", depth) + repeat("]", depth) + ") { id } }");
      attempt(c.schema, "{ items(filter: " + repeat("{min: ", depth) + "1" + repeat("}", depth) + ") { id } }");
      attempt(c.schema, "query($v: " + repeat("[", depth) + "Int" + repeat("]", depth) + ") { count }");
      attempt(c.schema, "query($f: Filter) { items(filter: $f) { id } }",
              "{\"f\":" + repeat("[", depth) + repeat("]", depth) + "}");
      attempt(c.schema, "query($f: Filter) { items(filter: $f) { id } }",
              "{\"f\":" + repeat("{\"min\":", depth) + "1" + repeat("}", depth) + "}");
      attempt(c.schema, "{ count }", repeat("[", depth));
   }
   // Selection sets 32 deep compile only where the schema is that deep; a
   // value 32 deep is refused by its type, 33 deep by the nesting rule.
   {
      const auto q = pql::compile(c.schema, "{ items(filter: {min: 1, tags: " + repeat("[", 34) + repeat("]", 34) + "}) { id } }");
      REQUIRE(!q.has_value());
      CHECK(q.error().message == "The value is nested too deeply.");
   }
   // Fragments that spread each other, themselves, and each other many times.
   CHECK(!attempt(c.schema, "{ ...A } fragment A on Query { ...B } fragment B on Query { ...A }"));
   CHECK(!attempt(c.schema, "{ search(text: \"x\") { ...A } } fragment A on SearchResult { ...A }"));
   {
      std::string chain = "{ ...F0 }";
      for (int i = 0; i < 40; ++i)
         chain += " fragment F" + std::to_string(i) + " on Query { ...F" + std::to_string(i + 1) + " }";
      chain += " fragment F40 on Query { count }";
      CHECK(!attempt(c.schema, chain));
      std::string bomb = "{ ...F0 }";
      for (int i = 0; i < 30; ++i)
         bomb += " fragment F" + std::to_string(i) + " on Query { ...F" + std::to_string(i + 1) + " ...F" +
                 std::to_string(i + 1) + " }";
      bomb += " fragment F30 on Query { count }";
      CHECK(!attempt(c.schema, bomb));
      std::string wide = "{";
      for (int i = 0; i < 70000; ++i)
         wide += " a" + std::to_string(i) + ": count";
      wide += " }";
      CHECK(!attempt(c.schema, wide));
      std::string heavy = "{";
      for (int i = 0; i < 40; ++i)
         heavy += " a" + std::to_string(i) + ": items(filter: {min: 1, tags: [\"" + std::string(2000, 'x') +
                  "\"]}) { id }";
      heavy += " }";
      CHECK(!attempt(c.schema, heavy));
   }
   CHECK(compiled > 0);
   CHECK(refused > 0);
}

TEST_CASE("pql client: a damaged schema is refused or harmless", "[graphql][pql][client][robust]")
{
   std::mt19937 rng(99);
   for (const char* path : {"schema.bin"})
   {
      const std::vector<char> bytes = read(conformance(path));
      const auto              cases = json_cases(conformance("cases.json"));
      CHECK(!pql::read_schema({}).has_value());
      std::size_t accepted = 0;
      for (int i = 0; i < 1500; ++i)
      {
         std::vector<char> damaged = bytes;
         if (i % 10 == 0)
            damaged.resize(rng() % damaged.size());
         else
            for (int e = 1 + static_cast<int>(rng() % 2); e > 0; --e)
            {
               const std::size_t at = rng() % damaged.size();
               damaged[at] = rng() % 2 ? static_cast<char>(rng()) : static_cast<char>(damaged[at] ^ (1 << (rng() % 8)));
            }
         const auto schema = pql::read_schema(damaged);
         if (!schema)
            continue;
         ++accepted;
         // Whatever it now says, compiling against it and reading with it
         // either works or says why not.
         for (std::size_t k = 0; k < cases.size(); k += 3)
         {
            const recorded& r = cases[k];
            const auto      q = pql::compile(*schema, r.text, {.variables = r.variables});
            if (q && !r.answer.empty())
               (void)pql::read_answer(*schema, *q, unhex(r.answer));
         }
      }
      CHECK(accepted > 0);
   }
}

TEST_CASE("pql client: the client over a transport", "[graphql][pql][client]")
{
   const std::vector<char> schema_bytes = read(conformance("schema.bin"));
   const std::vector<char> other_bytes  = read(fixture("gql_schema_rtokens.bin"));
   const auto              cases        = json_cases(conformance("cases.json"));
   CHECK(pql::schema_hash(schema_bytes) != pql::schema_hash(other_bytes));
   CHECK(pql::schema_hash({}) == 0x4fd0bfc1u);  // FNV-1a's offset basis, folded

   // A service that knows the recorded requests.
   int  schemas = 0, queries = 0;
   auto service = [&](const std::vector<char>& published)
   {
      return [&, published](const pql::post& p) -> std::expected<std::vector<char>, std::string>
      {
         if (p.what == pql::post::kind::schema)
         {
            ++schemas;
            return published;
         }
         ++queries;
         const std::string request = hex(p.body);
         for (const recorded& r : cases)
            if (r.compiles && r.request == request)
               return unhex(r.answer);
         return std::unexpected(std::string{"a request the service does not know"});
      };
   };

   SECTION("every recorded case, one schema fetch")
   {
      pql::client     client;
      pql::transport  send = service(schema_bytes);
      CHECK(client.schema() == nullptr);
      for (const recorded& r : cases)
      {
         INFO(r.name);
         const auto before = queries;
         const auto out    = client.try_graphql(r.text, send, {.variables = r.variables});
         REQUIRE(out.has_value());
         if (r.compiles)
         {
            CHECK(out->what == pql::outcome::kind::answer);
            CHECK(out->text == r.response);
            CHECK(queries == before + 1);
         }
         else
         {
            CHECK(out->what == pql::outcome::kind::not_compiled);
            CHECK(queries == before);
            const auto response = client.graphql(r.text, send, {.variables = r.variables});
            REQUIRE(response.has_value());
            CHECK(*response == pql::request_error(out->text));
         }
      }
      CHECK(client.schema() != nullptr);
      // Once at first, and once for each of the two runs of each query that
      // did not compile (is the schema still the service's?).
      std::size_t refused = 0;
      for (const recorded& r : cases)
         refused += !r.compiles;
      CHECK(schemas == 1 + 2 * static_cast<int>(refused));
   }

   SECTION("the service was upgraded: the schema is fetched again and the query compiled again")
   {
      pql::client client;
      // The client first holds another service's schema; this service
      // refuses what was compiled for it.
      const recorded* count = nullptr;
      for (const recorded& r : cases)
         if (r.text == "{ count }")
            count = &r;
      REQUIRE(count);
      bool           stale = true;
      int            refusals = 0;
      pql::transport send  = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
      {
         if (p.what == pql::post::kind::schema)
         {
            ++schemas;
            const auto out = stale ? other_bytes : schema_bytes;
            stale          = false;
            return out;
         }
         ++queries;
         if (hex(p.body) == count->request)
            return unhex(count->answer);
         ++refusals;
         return std::vector<char>{2};
      };
      // Against the stale schema `{ count }` does not compile: the schema is
      // asked for again, and the new one answers.
      const auto out = client.try_graphql("{ count }", send);
      REQUIRE(out.has_value());
      CHECK(out->what == pql::outcome::kind::answer);
      CHECK(out->text == count->response);
      CHECK(schemas == 2);
      CHECK(queries == 1);
      CHECK(refusals == 0);
   }

   SECTION("answer byte 2: one retry with a new schema, none with the same")
   {
      const recorded* count = nullptr;
      for (const recorded& r : cases)
         if (r.text == "{ count }")
            count = &r;
      REQUIRE(count);
      const std::string refused =
         "{\"errors\":[{\"message\":\"the service refused the query as compiled for other field definitions "
         "than the ones it publishes\"}]}";
      {
         // The same schema again: compiling again would change nothing.
         pql::client    client;
         pql::transport send = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
         {
            if (p.what == pql::post::kind::schema)
               return ++schemas, schema_bytes;
            return ++queries, std::vector<char>{2};
         };
         const auto out = client.graphql("{ count }", send);
         REQUIRE(out.has_value());
         CHECK(*out == refused);
         CHECK(schemas == 2);
         CHECK(queries == 1);
      }
      {
         // A schema that differs (here: only in its bytes' hash would do;
         // a field signature changed): the query is compiled and sent again.
         schemas = queries = 0;
         auto changed = pql::read_schema(schema_bytes);
         REQUIRE(changed.has_value());
         for (auto& slot : changed->objects[changed->query].slots)
            if (slot && slot->name == "count")
               slot->signature ^= 1;
         const std::vector<char> changed_bytes = psio::to_pssz(*changed);
         std::string             second;
         pql::client             client;
         pql::transport          send = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
         {
            if (p.what == pql::post::kind::schema)
               return ++schemas == 1 ? changed_bytes : schema_bytes;
            if (++queries == 1)
               return std::vector<char>{2};
            second = hex(p.body);
            return unhex(count->answer);
         };
         const auto out = client.graphql("{ count }", send);
         REQUIRE(out.has_value());
         CHECK(*out == count->response);
         CHECK(second == count->request);
         CHECK(schemas == 2);
         CHECK(queries == 2);

         // And a service that refuses both: the client says so.
         schemas = queries = 0;
         pql::client    again;
         pql::transport never = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
         {
            if (p.what == pql::post::kind::schema)
               return ++schemas == 1 ? changed_bytes : schema_bytes;
            return ++queries, std::vector<char>{2};
         };
         const auto none = again.graphql("{ count }", never);
         REQUIRE(none.has_value());
         CHECK(*none == refused);
         CHECK(queries == 2);
      }
   }

   SECTION("failures of the transport and of the schema are errors")
   {
      pql::client    client;
      pql::transport down = [](const pql::post&) -> std::expected<std::vector<char>, std::string>
      { return std::unexpected(std::string{"down"}); };
      CHECK(client.graphql("{ count }", down).error() == "down");
      pql::transport junk = [](const pql::post&) -> std::expected<std::vector<char>, std::string>
      { return std::vector<char>{1, 2, 3}; };
      CHECK(client.graphql("{ count }", junk).error().starts_with("the service's schema cannot be read: "));
      CHECK(!client.graphql("{ count }", pql::transport{}).has_value());
      pql::transport half = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
      {
         if (p.what == pql::post::kind::schema)
            return schema_bytes;
         return std::vector<char>{0, 9};
      };
      CHECK(client.graphql("{ count }", half).error() == "the answer is not a pql response");
   }

   SECTION("plain JSON: every 64-bit integer a number")
   {
      const recorded* scalars = nullptr;
      for (const recorded& r : cases)
         if (r.name == "scalars and flatten")
            scalars = &r;
      REQUIRE(scalars);
      pql::client    client = pql::client::plain_json();
      pql::transport send   = service(schema_bytes);
      const auto     out    = client.graphql(scalars->text, send);
      REQUIRE(out.has_value());
      CHECK(*out != scalars->response);
      CHECK(out->find("\"big\":18446744073709551612") != std::string::npos);
   }
}

// ── Introspection ────────────────────────────────────────────────────────
//
// conformance/pql/introspection.json: what the Rust client answers, from
// conformance/pql/schema.bin, to each query. The answer here must be the
// same text.
TEST_CASE("pql client: introspection, answered from the schema", "[graphql][pql][client][introspection]")
{
   const auto schema = schema_from(conformance("schema.bin"));
   const auto cases  = json_cases(conformance("introspection.json"));
   REQUIRE(cases.size() >= 14);
   std::size_t passed = 0;
   for (const recorded& r : cases)
   {
      INFO(r.name << ": " << r.text);
      CHECK(pql::is_introspection(r.text));
      const std::string response = pql::introspect(schema, r.text, r.variables);
      CHECK(response == r.response);
      passed += response == r.response;
   }
   CHECK(passed == cases.size());

   CHECK(!pql::is_introspection("{ count }"));
   CHECK(!pql::is_introspection("{ __schema { types { name } } count }"));
   CHECK(pql::is_introspection("{ __typename }"));
   CHECK(pql::is_introspection("query Q { ...R } fragment R on Query { ... { __type(name: \"Item\") { name } } }"));
   CHECK(!pql::is_introspection("{ ...R } fragment R on Query { ...R }"));
   CHECK(!pql::is_introspection("{ ...Missing }"));
   CHECK(!pql::is_introspection("{ __schema { types { name } }"));
   CHECK(!pql::is_introspection("mutation { __typename }"));
   CHECK(!pql::is_introspection("{ __typename } { __typename }"));
   CHECK(!pql::is_introspection(""));

   CHECK(pql::introspect(schema, "{ count }") ==
         "{\"errors\":[{\"message\":\"Not an introspection query: one query that selects only \\\"__schema\\\", "
         "\\\"__type\\\" or \\\"__typename\\\".\"}]}");
   CHECK(pql::introspect(schema, "{ __typename }") == "{\"data\":{\"__typename\":\"Query\"}}");
   // Through fragments on the query type, with directives and merged fields.
   CHECK(pql::introspect(schema,
                         "query($no: Boolean = false) { ...R t: __type(name: \"Shop\") { name } "
                         "t: __type(name: \"Shop\") { kind @skip(if: $no) description @include(if: $no) } }\n"
                         "fragment R on Query { __typename ... on Query { __schema { queryType { name } } } }") ==
         "{\"data\":{\"__typename\":\"Query\",\"__schema\":{\"queryType\":{\"name\":\"Query\"}},"
         "\"t\":{\"name\":\"Shop\",\"kind\":\"OBJECT\"}}}");
   // A list type, unwrapped to its end; then nothing more to unwrap.
   CHECK(pql::introspect(schema,
                         "{ __type(name: \"Item\") { fields { name type { kind ofType { kind ofType { kind ofType "
                         "{ kind name ofType { kind } } } } } } } }")
            .find("{\"name\":\"tags\",\"type\":{\"kind\":\"NON_NULL\",\"ofType\":{\"kind\":\"LIST\",\"ofType\":"
                  "{\"kind\":\"NON_NULL\",\"ofType\":{\"kind\":\"SCALAR\",\"name\":\"String\",\"ofType\":null}}}}}") !=
         std::string::npos);
   // Errors name the fields as the query wrote them.
   CHECK(pql::introspect(schema, "{ __type(name: 1) { name } }") ==
         "{\"errors\":[{\"message\":\"Argument \\\"name\\\" of field \\\"__type\\\" has an invalid value: 1 "
         "(line 1, column 3)\"}]}");
   CHECK(pql::introspect(schema, "{ __schema }") ==
         "{\"errors\":[{\"message\":\"Field \\\"__schema\\\" needs a selection of subfields. (line 1, column 3)\"}]}");
   CHECK(pql::introspect(schema, "{ __typename }", "[") .starts_with("{\"errors\":[{\"message\":"));

   // As deep as the query goes, and no deeper than the compiler lets it.
   auto nested = [](std::size_t depth)
   {
      std::string text = "{ __schema { queryType ";
      for (std::size_t i = 0; i < depth; ++i)
         text += "{ fields { type ";
      text += "{ name }";
      for (std::size_t i = 0; i < depth; ++i)
         text += " } }";
      return text + " } }";
   };
   CHECK(pql::introspect(schema, nested(4)).starts_with("{\"data\":{\"__schema\":{\"queryType\":{\"fields\":[{\"type\":{\"fields\":"));
   CHECK(pql::introspect(schema, nested(15)).starts_with("{\"data\":"));
   CHECK(pql::introspect(schema, nested(16)).starts_with("{\"errors\":"));
   CHECK(pql::introspect(schema, nested(1000)).starts_with("{\"errors\":"));

   // Garbage, and damaged schemas: an answer or an error, never a crash.
   std::mt19937            rng(5);
   const std::vector<char> bytes = read(conformance("schema.bin"));
   for (const recorded& r : cases)
   {
      for (int i = 0; i < 60; ++i)
      {
         std::string text = r.text;
         for (int e = 1 + static_cast<int>(rng() % 3); e > 0 && !text.empty(); --e)
         {
            const std::size_t at = rng() % text.size();
            switch (rng() % 3)
            {
               case 0: text.erase(at, 1 + rng() % 4); break;
               case 1: text.insert(at, 1, "{}()[]:$@!\"., x1-_"[rng() % 19]); break;
               default: text.insert(at, text.substr(rng() % text.size(), rng() % 12)); break;
            }
         }
         (void)pql::is_introspection(text);
         CHECK(pql::introspect(schema, text, r.variables).starts_with("{"));
      }
      for (int i = 0; i < 40; ++i)
      {
         std::vector<char> damaged = bytes;
         for (int e = 1 + static_cast<int>(rng() % 2); e > 0; --e)
            damaged[rng() % damaged.size()] = static_cast<char>(rng());
         if (const auto other = pql::read_schema(damaged))
            CHECK(pql::introspect(*other, r.text, r.variables).starts_with("{"));
      }
   }
}

TEST_CASE("pql client: the client answers introspection itself", "[graphql][pql][client][introspection]")
{
   const std::vector<char> schema_bytes = read(conformance("schema.bin"));
   const auto              cases        = json_cases(conformance("introspection.json"));
   int                     schemas = 0, queries = 0;
   pql::transport          send = [&](const pql::post& p) -> std::expected<std::vector<char>, std::string>
   {
      if (p.what == pql::post::kind::schema)
         return ++schemas, schema_bytes;
      return ++queries, std::vector<char>{2};
   };
   pql::client client;
   for (const recorded& r : cases)
   {
      INFO(r.name);
      const auto out = client.try_graphql(r.text, send, {.variables = r.variables});
      REQUIRE(out.has_value());
      CHECK(out->what == pql::outcome::kind::answer);
      CHECK(out->text == r.response);
   }
   // The schema was fetched once, and nothing was sent to the service.
   CHECK(schemas == 1);
   CHECK(queries == 0);
}

// ── The schema and a compiled query as text ──────────────────────────────
TEST_CASE("pql client: the schema as SDL", "[graphql][pql][client][text]")
{
   const std::vector<char> expected = read(conformance("schema.graphql"));
   REQUIRE(!expected.empty());
   CHECK(pql::to_sdl(schema_from(conformance("schema.bin"))) == std::string{expected.begin(), expected.end()});

   // The `schema` block: only when the roots are not found by name.
   auto schema = schema_from(conformance("schema.bin"));
   REQUIRE(schema.mutation.has_value());
   CHECK(!pql::to_sdl(schema).starts_with("schema {"));
   schema.objects[schema.query].name = "Root";
   CHECK(pql::to_sdl(schema).starts_with("schema {\n  query: Root\n  mutation: Mutation\n}\n\nscalar Filter\n\n"));
   schema.objects[schema.query].name = "Query";
   schema.mutation.reset();  // a type named Mutation that is not the root
   CHECK(pql::to_sdl(schema).starts_with("schema {\n  query: Query\n}\n\n"));
   schema.objects.back().slots.clear();
   CHECK(pql::to_sdl(schema).find("type Mutation\n\nunion SearchResult = Item | Shop\n") != std::string::npos);
   // Every corpus schema, and damaged ones: text, never a crash.
   std::mt19937 rng(11);
   for (const corpus& c : corpora())
      CHECK(pql::to_sdl(c.schema).ends_with("\n"));
   const std::vector<char> bytes = read(conformance("schema.bin"));
   for (int i = 0; i < 600; ++i)
   {
      std::vector<char> damaged = bytes;
      for (int e = 1 + static_cast<int>(rng() % 2); e > 0; --e)
         damaged[rng() % damaged.size()] = static_cast<char>(rng());
      if (const auto other = pql::read_schema(damaged))
         (void)pql::to_sdl(*other);
   }
}

TEST_CASE("pql client: a compiled query as GraphQL text", "[graphql][pql][client][text]")
{
   const auto schema = schema_from(conformance("schema.bin"));
   const auto cases  = json_cases(conformance("cases.json"));

   // conformance/pql/text.json: {name, request, graphql}.
   const std::vector<char> text = read(conformance("text.json"));
   psio::json_value        doc;
   REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, doc).ok());
   REQUIRE(doc.as_array());
   std::size_t passed = 0, total = 0;
   for (const auto& item : *doc.as_array())
   {
      ++total;
      const auto* name    = item.find("name");
      const auto* request = item.find("request");
      const auto* graphql = item.find("graphql");
      REQUIRE((name && name->as_string() && request && request->as_string() && graphql && graphql->as_string()));
      INFO(*name->as_string());
      const recorded* source = nullptr;
      for (const recorded& r : cases)
         if (r.name == *name->as_string())
            source = &r;
      REQUIRE(source);
      const auto query = pql::compile(schema, source->text, {.variables = source->variables});
      REQUIRE(query.has_value());
      const auto written = pql::to_graphql(schema, *query);
      REQUIRE(written.has_value());
      CHECK(*written == *graphql->as_string());
      const auto again = pql::compile(schema, *written);
      REQUIRE(again.has_value());
      CHECK(hex(again->request()) == *request->as_string());
      CHECK(again->keys == query->keys);
      passed += *written == *graphql->as_string() && hex(again->request()) == *request->as_string();
   }
   REQUIRE(total >= 21);
   CHECK(passed == total);
}

TEST_CASE("pql client: text of a query compiles to the query", "[graphql][pql][client][text]")
{
   for (const corpus& c : corpora())
   {
      std::size_t passed = 0, total = 0;
      for (const recorded& r : c.cases)
      {
         if (!r.compiles)
            continue;
         ++total;
         INFO(c.name << ": " << r.text);
         pql::compile_options options;
         options.variables = r.variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(c.schema, r.text, options);
         REQUIRE(query.has_value());
         const auto written = pql::to_graphql(c.schema, *query, &c.handlers);
         if (!written)
            FAIL_CHECK("not written: " << written.error());
         if (!written)
            continue;
         INFO(*written);
         const auto again = pql::compile(c.schema, *written, {.handlers = &c.handlers});
         if (!again)
            FAIL_CHECK("the text does not compile: " << again.error().to_string());
         if (!again)
            continue;
         CHECK(hex(again->request()) == hex(query->request()));
         CHECK(again->keys == query->keys);
         passed += again->request() == query->request() && again->keys == query->keys;
      }
      CHECK(passed == total);
   }
}

TEST_CASE("pql client: damaged pql is an error or text that parses", "[graphql][pql][client][text][robust]")
{
   std::mt19937 rng(31);
   std::size_t  written = 0, refused = 0;
   for (const corpus& c : corpora())
   {
      std::size_t n = 0;
      for (const recorded& r : c.cases)
      {
         if (!r.compiles || (c.cases.size() > 50 && n++ % 5 != 0))
            continue;
         pql::compile_options options;
         options.variables = r.variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(c.schema, r.text, options);
         REQUIRE(query.has_value());
         auto attempt = [&](const pql::compiled_query& damaged)
         {
            const auto out = pql::to_graphql(c.schema, damaged, &c.handlers);
            (void)pql::to_graphql(c.schema, damaged);
            if (!out)
            {
               ++refused;
               CHECK(!out.error().empty());
               return;
            }
            ++written;
            // Text that parses: whatever the compiler then says of it, it
            // is not a syntax error.
            psio::graphql::ast::document doc;
            pql::compile_error           error;
            INFO(*out);
            CHECK(pql::client_detail::parse_document(*out, doc, error));
         };
         for (std::size_t len = 0; len < query->pql.size(); ++len)
         {
            pql::compiled_query cut = *query;
            cut.pql.resize(len);
            attempt(cut);
         }
         for (int i = 0; i < 200; ++i)
         {
            pql::compiled_query damaged = *query;
            for (int e = 1 + static_cast<int>(rng() % 3); e > 0; --e)
            {
               const std::size_t at = rng() % damaged.pql.size();
               switch (rng() % 3)
               {
                  case 0: damaged.pql[at] = static_cast<char>(rng()); break;
                  case 1: damaged.pql[at] = static_cast<char>(damaged.pql[at] ^ (1 << (rng() % 8))); break;
                  default: damaged.pql[at] = static_cast<char>(damaged.pql[at] + (rng() % 2 ? 1 : -1)); break;
               }
            }
            attempt(damaged);
         }
         // Keys that are not the query's.
         pql::compiled_query keys = *query;
         keys.keys.pop_back();
         attempt(keys);
         keys = *query;
         keys.keys.push_back("extra");
         attempt(keys);
         keys = *query;
         keys.keys.front() = "not a name";
         attempt(keys);
      }
   }
   CHECK(written > 0);
   CHECK(refused > 0);
}

// The client does not write what the service refuses: an integer that is no
// value of the argument's type is an error where the query is compiled
// (rust/psio/tests/graphql_hardening.rs writes the schema).
TEST_CASE("pql client: an integer that is no value of the argument's type does not compile", "[graphql][pql]")
{
   const auto schema = schema_from(std::string{PSIO_PQL_FIXTURES} + "/pql_hardening_schema.bin");
   for (const char* text : {"{ tiny(v: 128) }", "{ tiny(v: 200) }", "{ tiny(v: 255) }", "{ tiny(v: -129) }",
                            "{ maybe(v: 200) }", "{ byte(v: 256) }", "{ byte(v: -1) }", "mutation { step(by: 200) }"})
   {
      INFO(text);
      CHECK_FALSE(pql::compile(schema, text).has_value());
   }
   for (const char* text : {"{ tiny(v: 127) }", "{ tiny(v: -128) }", "{ byte(v: 255) }", "{ small(v: 200) }"})
   {
      INFO(text);
      CHECK(pql::compile(schema, text).has_value());
   }
}
