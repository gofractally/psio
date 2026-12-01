// bench_pql_transcode — a pql answer to its GraphQL JSON: the schema-driven
// codec (pssz_to_json: bytes -> Value tree -> text) against the transcoder
// prepared once per query (pssz_transcode.hpp: bytes -> text).
//
// For a few recorded answers of each pql corpus (the largest and the median
// by size; the recorded cases of the client tests):
//
//   data     the response data alone: pssz_to_json / JsonTranscoder::transcode
//   answer   the whole answer: read_answer as it was before it used the
//            transcoder (old_read_answer below, its text unchanged) /
//            read_answer, the reader kept in the query
//   prepare  what the first answer to a query pays once: JsonTranscoder's
//            constructor
//
//   psio_bench_pql_transcode [fixtures_dir conformance_dir]
//
// The directories default to PSIO_PQL_FIXTURES / PSIO_PQL_CONFORMANCE
// (rust/psio/tests/fixtures, conformance/pql). Every timed pair is first
// checked to write the same text.

#include <psio/graphql/pql_client.hpp>
#include <psio/json_value.hpp>
#include <psio/name.hpp>
#include <psio/pssz_transcode.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
   namespace pql = psio::graphql::pql;
   namespace ir  = psio::pssz_ir;
   using ir::CustomHandlers;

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
         if (ns > 1e8)
         {
            best = ns / static_cast<double>(iterations);
            break;
         }
         iterations *= 4;
      }
      // The best of three more runs of that length.
      for (int run = 0; run < 3; ++run)
      {
         const auto start = clock::now();
         for (std::size_t i = 0; i < iterations; ++i)
            f();
         const double ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
         best            = std::min(best, ns / static_cast<double>(iterations));
      }
      return best;
   }

   volatile std::size_t sink;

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

   struct recorded
   {
      std::string name, text, variables, answer;
      bool        compiles = true;
   };
   std::vector<recorded> json_cases(const std::string& path)
   {
      const std::vector<char> text = read(path);
      psio::json_value        doc;
      std::vector<recorded>   out;
      if (!psio::decode_json_checked(psio::json{}, std::span<const char>{text}, doc).ok() || !doc.as_array())
         return out;
      for (const auto& item : *doc.as_array())
      {
         auto string = [&](const char* key) -> std::string
         {
            const auto* member = item.find(key);
            return member && member->as_string() ? *member->as_string() : std::string{};
         };
         recorded c{string("name"), string("text"), string("variables"), string("answer")};
         if (const auto* compiles = item.find("compiles"); compiles && compiles->as_bool())
            c.compiles = *compiles->as_bool();
         out.push_back(std::move(c));
      }
      return out;
   }
   std::vector<recorded> tsv_cases(const std::string& dir, const std::string& model)
   {
      std::vector<recorded> out;
      std::ifstream         cases(dir + "/pql_cpp_" + model + "_cases.tsv");
      std::ifstream         results(dir + "/pql_cpp_" + model + "_results.tsv");
      std::size_t           n = 0;
      for (std::string a, b; std::getline(cases, a) && std::getline(results, b);)
      {
         const auto ta = a.find('\t');
         const auto tb = b.find('\t');
         if (ta == std::string::npos || tb == std::string::npos)
            continue;
         out.push_back({model + " #" + std::to_string(n++), a.substr(0, ta), {}, b.substr(0, tb)});
      }
      return out;
   }

   std::uint64_t u64_le(std::span<const char> bytes)
   {
      std::uint64_t v = 0;
      for (std::size_t i = 0; i < 8; ++i)
         v |= std::uint64_t{static_cast<unsigned char>(bytes[i])} << (8 * i);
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
   // The handlers of the client tests (graphql_pql_client_tests.cpp).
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

   // read_answer as it was before it used the transcoder: the same frame,
   // the data through pssz_to_json.
   std::expected<std::string, std::string> old_read_answer(const pql::published_schema& schema,
                                                           const pql::compiled_query&   query,
                                                           std::span<const char>        answer,
                                                           const pql::read_options&     options = {})
   {
      namespace cd = pql::client_detail;
      const auto malformed = [] { return std::unexpected(std::string{"the answer is not a pql response"}); };
      if (answer.empty())
         return malformed();
      switch (static_cast<unsigned char>(answer[0]))
      {
         case 1:
         {
            const std::string_view why{answer.data() + 1, answer.size() - 1};
            if (!cd::valid_utf8(why))
               return malformed();
            return pql::request_error(why);
         }
         case 2: return pql::request_error(cd::other_definitions);
         case 0: break;
         default: return malformed();
      }
      if (answer.size() < 5)
         return malformed();
      std::size_t length = 0;
      for (int i = 0; i < 4; ++i)
         length |= std::size_t{static_cast<unsigned char>(answer[1 + i])} << (8 * i);
      if (length > answer.size() - 5)
         return malformed();
      const std::span<const char> data = answer.subspan(5, length);
      const std::span<const char> rest = answer.subspan(5 + length);
      if (!::psio::validate_strict<std::vector<pql::field_error>>(::psio::pssz{}, rest).ok())
         return malformed();
      const auto errors = ::psio::from_pssz<std::vector<pql::field_error>>(rest);
      for (const pql::field_error& e : errors)
         if (!cd::valid_utf8(e.message))
            return malformed();

      std::string out = "{\"data\":";
      if (data.empty())
         out += "null";
      else
      {
         const auto status =
            options.plain ? ::psio::pssz_ir::pssz_to_json(schema.ir, query.response, ::psio::json{}, data, out,
                                                          nullptr, options.handlers)
                          : ::psio::pssz_ir::pssz_to_json(schema.ir, query.response, ::psio::ijson{}, data, out,
                                                          nullptr, options.handlers);
         if (!status.ok())
            return std::unexpected(std::string{status.error().what});
      }
      if (!errors.empty())
      {
         const auto field_at = [&](std::uint32_t unit) -> std::optional<std::size_t>
         {
            const auto at = std::find(query.units.begin(), query.units.end(), unit);
            if (at == query.units.end())
               return std::nullopt;
            return static_cast<std::size_t>(at - query.units.begin());
         };
         out += ",\"errors\":[";
         for (std::size_t i = 0; i < errors.size(); ++i)
         {
            const pql::field_error& e = errors[i];
            if (i)
               out.push_back(',');
            out += "{\"message\":";
            cd::json_string(e.message, out);
            for (auto seg = e.path.rbegin(); seg != e.path.rend(); ++seg)
            {
               if (*seg & pql::INDEX)
                  continue;
               if (const auto at = field_at(*seg); at && *at < query.positions.size())
               {
                  const pql::position p = query.positions[*at];
                  out += ",\"locations\":[{\"line\":" + std::to_string(p.line) +
                         ",\"column\":" + std::to_string(p.column) + "}]";
               }
               break;
            }
            out += ",\"path\":[";
            for (std::size_t s = 0; s < e.path.size(); ++s)
            {
               if (s)
                  out.push_back(',');
               const std::uint32_t seg = e.path[s];
               if (seg & pql::INDEX)
                  out += std::to_string(seg & ~pql::INDEX);
               else if (const auto at = field_at(seg); at && *at < query.keys.size())
                  cd::json_string(query.keys[*at], out);
               else
                  cd::json_string("?", out);
            }
            out += "]}";
         }
         out.push_back(']');
      }
      out.push_back('}');
      return out;
   }

   struct corpus
   {
      std::string           name;
      std::vector<char>     schema_bytes;
      std::vector<recorded> cases;
      CustomHandlers        handlers;
   };

   bool run(const corpus& c, double& old_total, double& new_total)
   {
      const auto schema = pql::read_schema(c.schema_bytes);
      if (!schema)
      {
         std::printf("%s: the schema cannot be read\n", c.name.c_str());
         return false;
      }
      // The answers with data, by size: the largest and the median.
      struct candidate
      {
         const recorded*   r;
         std::vector<char> answer;
      };
      std::vector<candidate> with_data;
      for (const recorded& r : c.cases)
      {
         std::vector<char> answer = unhex(r.answer);
         if (r.compiles && answer.size() > 5 && answer[0] == 0 &&
             (answer[1] | answer[2] | answer[3] | answer[4]) != 0)
            with_data.push_back({&r, std::move(answer)});
      }
      if (with_data.empty())
         return false;
      std::stable_sort(with_data.begin(), with_data.end(),
                       [](const candidate& a, const candidate& b) { return a.answer.size() < b.answer.size(); });
      std::vector<const candidate*> chosen{&with_data.back()};
      if (with_data.size() > 2)
         chosen.push_back(&with_data[with_data.size() / 2]);

      for (const candidate* pick : chosen)
      {
         pql::compile_options options;
         options.variables = pick->r->variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(*schema, pick->r->text, options);
         if (!query)
         {
            std::printf("%s: %s does not compile\n", c.name.c_str(), pick->r->name.c_str());
            return false;
         }
         const std::span<const char> answer{pick->answer};
         std::size_t                 length = 0;
         for (std::size_t i = 0; i < 4; ++i)
            length |= std::size_t{static_cast<unsigned char>(answer[1 + i])} << (8 * i);
         const std::span<const char> data = answer.subspan(5, length);
         const pql::read_options     how{&c.handlers, false};

         const ir::JsonTranscoder reader(schema->ir, query->response, &c.handlers);
         std::string              old_text, new_text;
         const bool same_data =
            ir::pssz_to_json(schema->ir, query->response, psio::ijson{}, data, old_text, nullptr, &c.handlers).ok() &&
            reader.transcode(psio::ijson{}, data, new_text).ok() && old_text == new_text;
         const auto old_answer = old_read_answer(*schema, *query, answer, how);
         const auto new_answer = pql::read_answer(*schema, *query, answer, how);
         if (!same_data || !old_answer || !new_answer || *old_answer != *new_answer)
         {
            std::printf("%s: %s: the two readers disagree\n", c.name.c_str(), pick->r->name.c_str());
            return false;
         }

         std::string  out;
         const double data_old = ns_per_call(
            [&]
            {
               out.clear();
               (void)ir::pssz_to_json(schema->ir, query->response, psio::ijson{}, data, out, nullptr, &c.handlers);
               sink = out.size();
            });
         const double data_new = ns_per_call(
            [&]
            {
               out.clear();
               (void)reader.transcode(psio::ijson{}, data, out);
               sink = out.size();
            });
         const double answer_old =
            ns_per_call([&] { sink = old_read_answer(*schema, *query, answer, how).value_or("").size(); });
         const double answer_new =
            ns_per_call([&] { sink = pql::read_answer(*schema, *query, answer, how).value_or("").size(); });
         const double prepare = ns_per_call(
            [&]
            {
               const ir::JsonTranscoder once(schema->ir, query->response, &c.handlers);
               sink = once.nodes().first;
            });
         const auto [direct, deferred] = reader.nodes();
         std::string name              = pick->r->name;
         if (name.size() > 28)
            name = name.substr(0, 25) + "...";
         std::printf("%-12s %-28s %6zu %6zu %4zu/%-3zu %9.0f %9.0f %6.2fx %9.0f %9.0f %6.2fx %9.0f\n", c.name.c_str(),
                     name.c_str(), answer.size(), new_answer->size(), direct, deferred, data_old, data_new,
                     data_old / data_new, answer_old, answer_new, answer_old / answer_new, prepare);
         old_total += answer_old;
         new_total += answer_new;
      }
      return true;
   }
}  // namespace

int main(int argc, char** argv)
{
#if defined(PSIO_PQL_FIXTURES) && defined(PSIO_PQL_CONFORMANCE)
   std::string fixtures = PSIO_PQL_FIXTURES, conformance = PSIO_PQL_CONFORMANCE;
#else
   std::string fixtures, conformance;
#endif
   if (argc == 3)
   {
      fixtures    = argv[1];
      conformance = argv[2];
   }
   if (fixtures.empty() || conformance.empty())
   {
      std::printf("usage: %s fixtures_dir conformance_dir\n", argv[0]);
      return 2;
   }
   std::vector<corpus> corpora;
   corpora.push_back({"conformance", read(conformance + "/schema.bin"), json_cases(conformance + "/cases.json"),
                      CustomHandlers{}});
   corpora.push_back({"rtokens", read(fixtures + "/gql_schema_rtokens.bin"),
                      json_cases(fixtures + "/pql_rust_rtokens.json"), rtokens_handlers()});
   for (const char* model : {"gqlt", "gqls"})
      corpora.push_back({model, read(fixtures + "/pql_cpp_" + model + "_schema.bin"), tsv_cases(fixtures, model),
                         cpp_model_handlers()});

   std::printf("ns per answer (I-JSON, the corpus's handlers); nodes: direct/deferred\n");
   std::printf("%-12s %-28s %6s %6s %8s %9s %9s %7s %9s %9s %7s %9s\n", "corpus", "case", "bytes", "json", "nodes",
               "data old", "data new", "ratio", "ans old", "ans new", "ratio", "prepare");
   double old_total = 0, new_total = 0;
   bool   ok        = true;
   for (const corpus& c : corpora)
      ok = run(c, old_total, new_total) && ok;
   if (new_total > 0)
      std::printf("all answers: %.0f ns old, %.0f ns new, %.2fx\n", old_total, new_total, old_total / new_total);
   return ok ? 0 : 1;
}
