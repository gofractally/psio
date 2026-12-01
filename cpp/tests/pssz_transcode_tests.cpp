// psio/pssz_transcode.hpp — PSSZ bytes straight to JSON text.
//
// The transcoder has no text of its own to be right about: it must write
// what pssz_to_json writes and refuse what pssz_to_json refuses. So the test
// is a differential one, over bytes somebody else recorded:
//
//   conformance/pssz-vectors.json   every automatic-profile vector, as its
//                                   type, in both text formats, with no
//                                   handlers, with the fixture's handlers and
//                                   under require_all; then every truncation
//                                   and byte damage of it
//   the pql corpora                 the recorded answers of the client tests
//                                   (graphql_pql_client_tests.cpp): the data
//                                   of each as the query's response type, and
//                                   read_answer over it; then damaged answers
//
// Run under -fsanitize=address,undefined: the damaged bytes are on the heap,
// so a read past the end is seen.

#include <psio/graphql/pql_client.hpp>
#include <psio/json.hpp>
#include <psio/json_value.hpp>
#include <psio/name.hpp>
#include <psio/pssz.hpp>
#include <psio/pssz_ir_json.hpp>
#include <psio/pssz_transcode.hpp>
#include <psio/reflect.hpp>

#include <catch.hpp>

#include <charconv>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "custom_conformance_types.hpp"

namespace transcode_conf
{
   struct TypeRow
   {
      std::string id;
      bool        ir = false;
   };
   PSIO_REFLECT(TypeRow, id, ir)

   struct PsszRow
   {
      std::string name;
      std::string type;
      std::string format;
      std::string hex;
      std::string expect;
   };
   PSIO_REFLECT(PsszRow, name, type, format, hex, expect)

   struct PsszFixture
   {
      std::uint32_t        version = 0;
      std::string          schema_ir;
      std::vector<TypeRow> types;
      std::vector<PsszRow> vectors;
   };
   PSIO_REFLECT(PsszFixture, version, schema_ir, types, vectors)
}  // namespace transcode_conf

namespace
{
   namespace ir  = psio::pssz_ir;
   namespace st  = psio::schema_types;
   namespace pql = psio::graphql::pql;
   using Bytes   = std::vector<char>;

   Bytes from_hex(std::string_view hex)
   {
      auto nibble = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
      Bytes out;
      for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
         out.push_back(static_cast<char>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
      return out;
   }
   Bytes read_file(const std::string& path)
   {
      std::ifstream f(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(f), {}};
   }

   struct tally
   {
      std::size_t values = 0, accepted = 0, rejected = 0, unknown = 0;
   };

   // One value, both ways: the same decision, and when it is accepted the
   // same text and the same `has_unknown`; when it is refused the output is
   // as it was. `bytes` is copied to the heap at its exact size.
   void same(const st::Schema& schema, const st::AnyType& root, const ir::JsonTranscoder& reader,
             const ir::CustomHandlers* handlers, std::span<const char> bytes, tally& t)
   {
      const auto            heap = std::make_unique<char[]>(bytes.size() ? bytes.size() : 1);
      std::copy(bytes.begin(), bytes.end(), heap.get());
      std::span<const char> in{heap.get(), bytes.size()};
      for (const bool ijson : {false, true})
      {
         std::string expected = "<", got = "<";
         bool        expected_unknown = false, got_unknown = false;
         const auto  old = ijson ? ir::pssz_to_json(schema, root, psio::ijson{}, in, expected,
                                                    &expected_unknown, handlers)
                                 : ir::pssz_to_json(schema, root, psio::json{}, in, expected,
                                                    &expected_unknown, handlers);
         const auto  now = reader.transcode(ijson, in, got, &got_unknown);
         ++t.values;
         if (old.ok() != now.ok())
         {
            const std::string_view why = old.ok() ? now.error().what : old.error().what;
            FAIL_CHECK((ijson ? "ijson" : "json")
                       << ": pssz_to_json " << (old.ok() ? "accepts" : "refuses")
                       << ", the transcoder does not: " << why);
            continue;
         }
         CHECK(got == expected);
         if (old.ok())
         {
            ++t.accepted;
            t.unknown += expected_unknown;
            if (got_unknown != expected_unknown)
               FAIL_CHECK("has_unknown differs");
         }
         else
            ++t.rejected;
      }
   }

   // `bytes`, cut short and damaged.
   template <typename Check>
   void damage(const Bytes& bytes, std::mt19937& rng, Check&& check)
   {
      const std::size_t step = bytes.size() > 400 ? 7 : 1;
      for (std::size_t len = 0; len < bytes.size(); len += step)
         check(std::span<const char>{bytes.data(), len});
      // Every byte of the head flipped (where the headers and offsets are).
      for (std::size_t at = 0; at < bytes.size() && at < 96; ++at)
      {
         Bytes damaged = bytes;
         damaged[at]   = static_cast<char>(damaged[at] ^ 0xff);
         check(std::span<const char>{damaged});
         damaged[at] = static_cast<char>(bytes[at] ^ 1);
         check(std::span<const char>{damaged});
      }
      for (int i = 0; i < 24 && !bytes.empty(); ++i)
      {
         Bytes     damaged = bytes;
         const int edits   = 1 + static_cast<int>(rng() % 3);
         for (int e = 0; e < edits; ++e)
         {
            const std::size_t at = rng() % damaged.size();
            switch (rng() % 5)
            {
               case 0: damaged[at] = static_cast<char>(rng()); break;
               case 1: damaged[at] = static_cast<char>(damaged[at] ^ (1 << (rng() % 8))); break;
               case 2: damaged[at] = static_cast<char>(0xFF); break;
               case 3: damaged[at] = static_cast<char>(damaged[at] + 1); break;
               default: damaged[at] = 0; break;
            }
         }
         check(std::span<const char>{damaged});
      }
      // A byte more than the value has.
      Bytes longer = bytes;
      longer.push_back(0);
      check(std::span<const char>{longer});
   }
}  // namespace

TEST_CASE("pssz transcode: the conformance vectors read as pssz_to_json reads them",
          "[pssz][transcode][conformance]")
{
   using namespace transcode_conf;
   std::ifstream     in(PSIO_PSSZ_VECTORS, std::ios::binary);
   std::stringstream buffer;
   buffer << in.rdbuf();
   const std::string text = buffer.str();
   REQUIRE(!text.empty());
   PsszFixture fx;
   REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, fx).ok());
   const Bytes schema_bytes = from_hex(fx.schema_ir);
   REQUIRE(psio::validate<psio::Schema>(psio::pssz{}, std::span<const char>{schema_bytes}).ok());
   const psio::Schema schema =
      psio::decode<psio::Schema>(psio::pssz{}, std::span<const char>{schema_bytes});

   ir::CustomHandlers registered;
   custom_conf::for_each_custom(
      [&]<typename T>(std::type_identity<T>) { registered.template add<T>(); });
   ir::CustomHandlers strict;
   strict.require_all = true;
   struct setup
   {
      const char*               name;
      const ir::CustomHandlers* handlers;
      bool                      damaged;
   };
   const setup setups[] = {{"no handlers", nullptr, true},
                           {"the fixture's handlers", &registered, true},
                           {"require_all", &strict, false}};

   for (const setup& s : setups)
   {
      std::map<std::string, std::unique_ptr<ir::JsonTranscoder>> readers;
      std::map<std::string, st::AnyType>                         roots;
      std::size_t whole = 0, mixed = 0, direct = 0, nodes_direct = 0, nodes_deferred = 0;
      for (const auto& type : fx.types)
      {
         if (!type.ir)
            continue;
         roots.emplace(type.id, st::AnyType{st::Type{type.id}});
         auto reader = std::make_unique<ir::JsonTranscoder>(schema, roots.at(type.id), s.handlers);
         const auto [d, f] = reader->nodes();
         if (reader->whole_deferred())
            ++whole;
         else
         {
            ++(f ? mixed : direct);
            nodes_direct += d;
            nodes_deferred += f;
         }
         CHECK(reader->current());
         readers.emplace(type.id, std::move(reader));
      }
      // The fixture exercises the direct reader, not only the deferral.
      CHECK(direct >= 60);
      CHECK(mixed >= 10);
      CHECK(whole >= 10);

      std::mt19937 rng(20261201);
      tally        whole_values, direct_values, damaged_values;
      std::size_t  vectors = 0;
      for (const auto& row : fx.vectors)
      {
         if (row.format != "auto" || !readers.count(row.type))
            continue;
         INFO(s.name << ": " << row.name);
         const Bytes               bytes  = from_hex(row.hex);
         const ir::JsonTranscoder& reader = *readers.at(row.type);
         const st::AnyType&        root   = roots.at(row.type);
         ++vectors;
         same(schema, root, reader, s.handlers, bytes,
              reader.whole_deferred() ? whole_values : direct_values);
         // (bytes given whole to pssz_to_json have nothing to differ in)
         if (s.damaged && !reader.whole_deferred())
            damage(bytes, rng, [&](std::span<const char> damaged)
                   { same(schema, root, reader, s.handlers, damaged, damaged_values); });
      }
      CHECK(vectors >= 1800);
      CHECK(direct_values.accepted >= 500);
      CHECK(direct_values.rejected >= 100);
      CHECK(direct_values.unknown >= 50);
      if (s.damaged)
      {
         CHECK(damaged_values.accepted >= 10000);
         CHECK(damaged_values.rejected >= 10000);
      }
      WARN(s.name << ": types " << direct << " direct, " << mixed << " with deferred nodes ("
                  << nodes_direct << " direct nodes, " << nodes_deferred << " deferred), " << whole
                  << " deferred whole; " << vectors << " vectors; values through a prepared type "
                  << direct_values.accepted << " accepted (" << direct_values.unknown
                  << " with unknown fields), " << direct_values.rejected
                  << " refused; through a type deferred whole " << whole_values.values
                  << "; damaged " << damaged_values.accepted << " accepted ("
                  << damaged_values.unknown << " with unknown fields), " << damaged_values.rejected
                  << " refused");
   }
}

namespace
{
   st::AnyType u(std::uint32_t bits) { return st::AnyType{st::Int{bits, false}}; }
   st::AnyType s(std::uint32_t bits) { return st::AnyType{st::Int{bits, true}}; }
   st::AnyType custom(std::string id, st::AnyType inner)
   {
      return st::AnyType{st::Custom{st::Box<st::AnyType>{std::move(inner)}, std::move(id)}};
   }
   st::AnyType list(st::AnyType inner) { return st::AnyType{st::List{st::Box<st::AnyType>{std::move(inner)}}}; }
   st::AnyType option(st::AnyType inner)
   {
      return st::AnyType{st::Option{st::Box<st::AnyType>{std::move(inner)}}};
   }
   st::Member member(std::string name, st::AnyType type, std::vector<st::Attribute> attributes = {})
   {
      return st::Member{std::move(name), st::Box<st::AnyType>{std::move(type)}, std::move(attributes)};
   }
   st::AnyType string_type() { return custom("utf8", list(u(8))); }

   // Values of `root` to damage: written by the schema-driven encoder from
   // text.
   Bytes encoded(const st::Schema& schema, const st::AnyType& root, std::string_view json,
                 const ir::CustomHandlers* handlers = nullptr)
   {
      Bytes      out;
      const auto status = ir::json_to_pssz(schema, root, psio::json{}, std::span<const char>{json.data(), json.size()},
                                           out, nullptr, psio::json_parser::automatic, handlers);
      INFO(json << ": " << (status.ok() ? std::string_view{} : status.error().what));
      REQUIRE(status.ok());
      return out;
   }
}  // namespace

TEST_CASE("pssz transcode: shapes built by hand", "[pssz][transcode]")
{
   st::Schema schema;
   // An enum over a signed byte, a text custom type over u64 and over a
   // byte array, an untagged variant of two records, optionals of both
   // kinds, lists of fixed and of variable elements.
   const st::AnyType level{st::Enum{st::Box<st::AnyType>{s(8)}, {{"low", 0}, {"neg", 0xFFFF'FFFF'FFFF'FFFFull}, {"top", 127}}}};
   const st::AnyType account = custom("Account", u(64));
   const st::AnyType digest  = custom(
      "Digest", custom("hex", st::AnyType{st::Array{st::Box<st::AnyType>{u(8)}, 4}}));
   const st::AnyType plain   = custom("Plain", u(16));
   // A text custom type over a fixed record of an integer and a bool.
   const st::AnyType pair = custom(
      "Pair", st::AnyType{st::Struct{{member("n", u(32)), member("on", custom("bool", u(1)))}, {}}});
   const st::AnyType blob  = custom("hex", list(u(8)));
   const st::AnyType three = custom("hex", st::AnyType{st::Array{st::Box<st::AnyType>{u(8)}, 3}});
   const st::AnyType left{st::Object{{member("a", u(32)), member("note", option(string_type()))}, {}}};
   const st::AnyType right{st::Struct{{member("x", s(16)), member("y", st::AnyType{st::Float{11, 52}})}, {}}};
   const st::AnyType either{
      st::Variant{{member("Left", left), member("Right", right)}, {st::Attribute{"untagged", std::nullopt}}}};
   const st::AnyType tagged{st::Variant{{member("Left", left), member("Right", right)}, {}}};
   // (an untagged variant of two records has no text a reader can tell
   // apart: the values are written as the tagged twin, which has the same
   // bytes)
   const auto record_of = [&](const st::AnyType& either)
   {
      return st::AnyType{st::Object{
      {member("level", level), member("owner", account), member("digest", digest), member("plain", plain),
       member("big", u(64)), member("small", s(64)), member("flag", custom("bool", u(1))),
       member("ratio", st::AnyType{st::Float{8, 23}}), member("name", string_type()),
       member("raw", custom("string", list(u(8)))), member("levels", list(level)),
       member("names", list(string_type())), member("each", list(either)), member("tagged", tagged),
       member("wide", u(128)), member("minus", s(128)), member("huge", u(256)), member("pair", pair),
       member("blob", blob), member("three", three), member("when", custom("time-point-micros", s(64))),
       member("day", custom("time-point-seconds", u(32))), member("took", custom("duration-millis", s(64))),
       member("bounded", st::AnyType{st::BoundedList{st::Box<st::AnyType>{u(16)}, 5}}),
       member("maybe", option(u(32))), member("maybe_list", option(list(u(16)))),
       member("tail", option(either))},
      {}}};
   };
   const st::AnyType root   = record_of(either);
   const st::AnyType writer = record_of(tagged);

   ir::CustomHandlers          handlers;
   ir::CustomHandlers::Handler account_text;
   account_text.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
   {
      if (bytes.size() != 8)
         return psio::codec_fail("Account: not its wire form", 0, "pssz");
      std::uint64_t v = 0;
      for (int i = 0; i < 8; ++i)
         v |= std::uint64_t{static_cast<unsigned char>(bytes[static_cast<std::size_t>(i)])} << (8 * i);
      if (v == 13)
         return psio::codec_fail("Account: no text", 0, "pssz");
      text += "acct-" + std::to_string(v);
      return psio::codec_ok();
   };
   account_text.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
   {
      std::uint64_t v   = 0;
      const auto    res = std::from_chars(text.data() + 5, text.data() + text.size(), v);
      if (!text.starts_with("acct-") || res.ec != std::errc{})
         return psio::codec_fail("Account", 0, "pssz");
      for (int i = 0; i < 8; ++i)
         out.push_back(static_cast<char>(v >> (8 * i)));
      return psio::codec_ok();
   };
   account_text.check = [](std::span<const char> bytes) -> psio::codec_status
   {
      return bytes.size() == 8 && bytes[7] == 0 ? psio::codec_ok()
                                                : psio::codec_fail("Account: too large", 0, "pssz");
   };
   handlers.add("Account", account_text);
   ir::CustomHandlers::Handler digest_text;
   digest_text.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
   {
      text += "d:";
      for (const char c : bytes)
         text += static_cast<char>('a' + (static_cast<unsigned char>(c) & 15));
      return psio::codec_ok();
   };
   digest_text.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
   {
      if (text.size() != 6)
         return psio::codec_fail("Digest", 0, "pssz");
      for (const char c : text.substr(2))
         out.push_back(static_cast<char>(c - 'a'));
      return psio::codec_ok();
   };
   handlers.add("Digest", digest_text);
   ir::CustomHandlers::Handler pair_text;
   pair_text.to_text = [](std::span<const char> bytes, std::string& text) -> psio::codec_status
   {
      if (bytes.size() != 5)
         return psio::codec_fail("Pair: not its wire form", 0, "pssz");
      text += std::to_string(static_cast<unsigned char>(bytes[0])) + (bytes[4] ? "+" : "-");
      return psio::codec_ok();
   };
   pair_text.from_text = [](std::string_view text, std::vector<char>& out) -> psio::codec_status
   {
      if (text.size() != 2)
         return psio::codec_fail("Pair", 0, "pssz");
      out.insert(out.end(), {static_cast<char>(text[0] - '0'), 0, 0, 0, static_cast<char>(text[1] == '+')});
      return psio::codec_ok();
   };
   handlers.add("Pair", pair_text);

   const ir::JsonTranscoder bare(schema, root);
   const ir::JsonTranscoder bound(schema, root, &handlers);
   CHECK(!bare.whole_deferred());
   CHECK(!bound.whole_deferred());
   // Deferred: the tagged variant and the bounded list.
   CHECK(bound.nodes().second == 2);
   CHECK(bare.nodes().second == 2);
   CHECK(bound.nodes().first >= 40);

   const std::string_view texts[] = {
      R"({"level":"neg","owner":"acct-7","digest":"d:abcd","plain":9,"big":18446744073709551615,
          "small":-9223372036854775808,"flag":true,"ratio":0.1,"name":"n\"é\n","raw":"r",
          "levels":["low","top",5,-3],"names":["a","","ccc"],
          "each":[[0,{"a":1,"note":"x"}],[1,{"x":-2,"y":1e300}],[0,{"a":3,"note":null}]],
          "tagged":[1,{"x":1,"y":2.5}],"wide":340282366920938463463374607431768211455,
          "minus":-170141183460469231731687303715884105728,
          "huge":115792089237316195423570985008687907853269984665640564039457584007913129639935,
          "pair":"7+","blob":[0,1,254,255],"three":[1,2,3],"when":"2024-02-29T23:59:59.000001Z",
          "day":"2106-02-07T06:28:15Z","took":-9007199254740993,"bounded":[1,2,3,4,5],
          "maybe":4,"maybe_list":[1,2],"tail":[0,{"a":1,"note":null}]})",
      R"({"level":3,"owner":"acct-0","digest":"d:aaaa","plain":0,"big":9007199254740991,
          "small":-9007199254740992,"flag":false,"ratio":-0,"name":"","raw":"",
          "levels":[],"names":[],"each":[],"tagged":[0,{"a":1,"note":"q"}],"wide":0,
          "minus":0,"huge":0,"pair":"0-","blob":[],"three":[0,0,0],"when":"1970-01-01T00:00:00.000000Z",
          "day":"1970-01-01T00:00:00Z","took":0,"bounded":[],
          "maybe":null,"maybe_list":[],"tail":null})",
      R"({"level":"top","owner":"acct-13","digest":"d:pppp","plain":65535,"big":9007199254740992,
          "small":9223372036854775807,"flag":true,"ratio":3.4028235e38,"name":"￾","raw":"x",
          "levels":["neg"],"names":["\u0001"],"each":[[1,{"x":0,"y":0}]],"tagged":[1,{"x":0,"y":0}],
          "wide":1,"minus":-1,"huge":9007199254740993,"pair":"9+","blob":[7],"three":[255,0,255],
          "when":"0000-01-01T00:00:00.000000Z","day":"2000-01-01T00:00:00Z","took":9007199254740991,
          "bounded":[65535],"maybe":0,"maybe_list":null,"tail":[1,{"x":1,"y":-0.5}]})",
   };
   std::mt19937 rng(7);
   tally        values, damaged;
   for (const auto text : texts)
   {
      const Bytes bytes = encoded(schema, writer, text, &handlers);
      INFO(text);
      same(schema, root, bare, nullptr, bytes, values);
      same(schema, root, bound, &handlers, bytes, values);
      damage(bytes, rng, [&](std::span<const char> bad)
             {
                same(schema, root, bare, nullptr, bad, damaged);
                same(schema, root, bound, &handlers, bad, damaged);
             });
   }
   // (the third value has an account with no text and, under ijson, a
   // noncharacter: refused by both readers)
   CHECK(values.accepted >= 9);
   CHECK(values.rejected >= 2);
   CHECK(damaged.accepted >= 500);
   CHECK(damaged.rejected >= 500);

   SECTION("the text itself")
   {
      const Bytes bytes = encoded(schema, writer, texts[0], &handlers);
      std::string json = "x", ijson;
      bool        unknown = true;
      REQUIRE(bound.transcode(psio::json{}, bytes, json, &unknown).ok());
      REQUIRE(bound.transcode(psio::ijson{}, bytes, ijson).ok());
      CHECK(!unknown);
      CHECK(json.starts_with(R"(x{"level":"neg","owner":"acct-7","digest":"d:abcd","plain":9,)"
                             R"("big":18446744073709551615,"small":-9223372036854775808,"flag":true,)"));
      CHECK(ijson.starts_with(R"({"level":"neg","owner":"acct-7","digest":"d:abcd","plain":9,)"
                              R"("big":"18446744073709551615","small":"-9223372036854775808","flag":true,)"));
      for (const std::string_view part :
           {R"("each":[{"a":1,"note":"x"},{"x":-2,"y":1e+300},{"a":3,"note":null}])", R"("pair":"7+")",
            R"("blob":[0,1,254,255])", R"("when":"2024-02-29T23:59:59.000001Z")", R"("took":-9007199254740993)",
            R"("tagged":[1,{"x":1,"y":2.5}])", R"("tail":{"a":1,"note":null}})"})
      {
         INFO(part << " in " << json);
         CHECK(json.find(part) != std::string::npos);
      }
      for (const std::string_view part :
           {R"("blob":"0001FEFF")", R"("took":"-9007199254740993")", R"("tagged":{"Right":{"x":1,"y":2.5}})",
            R"("minus":"-170141183460469231731687303715884105728")"})
      {
         INFO(part << " in " << ijson);
         CHECK(ijson.find(part) != std::string::npos);
      }
      // A refused value leaves the output as it was.
      std::string out = "kept";
      CHECK(!bound.transcode(psio::json{}, std::span<const char>{bytes.data(), bytes.size() - 1}, out).ok());
      CHECK(out == "kept");
   }

   SECTION("the registry is looked at on every call")
   {
      // Prepared when "Plain" had no handler (its inner type's text) ...
      ir::CustomHandlers       changing = handlers;
      const ir::JsonTranscoder reader(schema, root, &changing);
      const Bytes              bytes = encoded(schema, writer, texts[1], &changing);
      tally                    t;
      CHECK(reader.current());
      same(schema, root, reader, &changing, bytes, t);
      // ... and read after it was given a text: the text is the handler's.
      ir::CustomHandlers::Handler plain_text;
      plain_text.to_text = [](std::span<const char>, std::string& text) -> psio::codec_status
      {
         text += "plain";
         return psio::codec_ok();
      };
      changing.add("Plain", plain_text);
      CHECK(!reader.current());
      same(schema, root, reader, &changing, bytes, t);
      std::string out;
      REQUIRE(reader.transcode(psio::json{}, bytes, out).ok());
      CHECK(out.find("\"plain\":\"plain\"") != std::string::npos);
      // A text handler that became a JSON one, and a registry made strict.
      ir::CustomHandlers       other = handlers;
      const ir::JsonTranscoder second(schema, root, &other);
      account_text.to_json = [](std::span<const char>, const ir::JsonContext&, std::string& json) -> psio::codec_status
      {
         json += "{\"account\":true}";
         return psio::codec_ok();
      };
      other.add("Account", account_text);
      CHECK(!second.current());
      same(schema, root, second, &other, bytes, t);
      ir::CustomHandlers       third = handlers;
      const ir::JsonTranscoder last(schema, root, &third);
      third.require_all = true;
      CHECK(!last.current());
      same(schema, root, last, &third, bytes, t);
      CHECK(t.accepted == 6);
      CHECK(t.rejected == 2);  // require_all: "Plain" has no handler
   }
}

TEST_CASE("pssz transcode: what is deferred whole", "[pssz][transcode]")
{
   // A recursive type, a type nested past half the depth limit, a type the
   // codec refuses, and a type whose expansion is too large to prepare: each
   // is given to pssz_to_json, and reads as it does.
   st::Schema schema;
   schema.insert("Tree", st::AnyType{st::Object{
                            {member("value", u(32)), member("children", list(st::AnyType{st::Type{"Tree"}}))}, {}}});
   st::AnyType deep = u(8);
   for (int i = 0; i < 40; ++i)
      deep = option(list(std::move(deep)));
   schema.insert("Deep", deep);
   st::AnyType shallow = u(8);
   for (int i = 0; i < 12; ++i)
      shallow = option(list(std::move(shallow)));
   schema.insert("Shallow", shallow);
   schema.insert("Refused", st::AnyType{st::Object{{member("a", u(24))}, {}}});
   // 2^20 leaves through 20 named records of two members each.
   schema.insert("Wide0", st::AnyType{st::Object{{member("a", u(8)), member("b", u(8))}, {}}});
   for (int i = 1; i <= 20; ++i)
   {
      const std::string below = "Wide" + std::to_string(i - 1);
      schema.insert("Wide" + std::to_string(i),
                    st::AnyType{st::Struct{{member("a", st::AnyType{st::Type{below}}),
                                            member("b", st::AnyType{st::Type{below}})},
                                           {}}});
   }

   for (const char* name : {"Tree", "Deep", "Refused", "Wide20", "Missing"})
   {
      INFO(name);
      const st::AnyType        root{st::Type{name}};
      const ir::JsonTranscoder reader(schema, root);
      CHECK(reader.whole_deferred());
      CHECK(reader.nodes() == std::pair<std::size_t, std::size_t>{0, 1});
   }
   {
      const st::AnyType        root{st::Type{"Shallow"}};
      const ir::JsonTranscoder reader(schema, root);
      CHECK(!reader.whole_deferred());
      CHECK(reader.nodes().second == 0);
   }

   tally              t;
   std::mt19937       rng(11);
   const st::AnyType  tree{st::Type{"Tree"}};
   const Bytes        nested = encoded(
      schema, tree, R"({"value":1,"children":[{"value":2,"children":[]},{"value":3,"children":[{"value":4,"children":[]}]}]})");
   const ir::JsonTranscoder tree_reader(schema, tree);
   same(schema, tree, tree_reader, nullptr, nested, t);
   damage(nested, rng, [&](std::span<const char> bad) { same(schema, tree, tree_reader, nullptr, bad, t); });

   // Lists nested as deep as the bytes say: the depth limit is the codec's.
   const st::AnyType        deep_root{st::Type{"Deep"}};
   const ir::JsonTranscoder deep_reader(schema, deep_root);
   const st::AnyType        shallow_root{st::Type{"Shallow"}};
   const ir::JsonTranscoder shallow_reader(schema, shallow_root);
   for (std::size_t n = 0; n < 200; ++n)
   {
      // n bytes of 1 / 4 / 0: selectors and offset tables, to any depth.
      for (const char fill : {'\x01', '\x04', '\x00'})
      {
         Bytes bytes(n, fill);
         same(schema, deep_root, deep_reader, nullptr, bytes, t);
         same(schema, shallow_root, shallow_reader, nullptr, bytes, t);
         for (std::size_t i = 0; i < n; i += 5)
            bytes[i] = static_cast<char>(i % 3 ? 1 : 4);
         same(schema, deep_root, deep_reader, nullptr, bytes, t);
         same(schema, shallow_root, shallow_reader, nullptr, bytes, t);
      }
   }
   const Bytes        refused_bytes{1, 2, 3};
   const st::AnyType  refused{st::Type{"Refused"}};
   same(schema, refused, ir::JsonTranscoder(schema, refused), nullptr, refused_bytes, t);
   CHECK(t.accepted > 0);
   CHECK(t.rejected > 0);
}

// ── The pql corpora ────────────────────────────────────────────────────────
namespace
{
   using ir::CustomHandlers;

   std::string fixture(const std::string& name) { return std::string{PSIO_PQL_FIXTURES} + "/" + name; }
   std::string conformance(const std::string& name) { return std::string{PSIO_PQL_CONFORMANCE} + "/" + name; }

   pql::published_schema schema_from(const std::string& path)
   {
      const Bytes bytes = read_file(path);
      REQUIRE(!bytes.empty());
      auto schema = pql::read_schema(bytes);
      REQUIRE(schema.has_value());
      return std::move(*schema);
   }

   struct recorded
   {
      std::string name, text, variables;
      bool        compiles = true;
      std::string answer;  // hex
      std::string response;
   };
   std::vector<recorded> json_cases(const std::string& path)
   {
      const Bytes      text = read_file(path);
      psio::json_value doc;
      REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, doc).ok());
      const auto* array = doc.as_array();
      REQUIRE(array);
      std::vector<recorded> out;
      for (const auto& item : *array)
      {
         auto string = [&](const char* key) -> std::string
         {
            const auto* found = item.find(key);
            return found && found->as_string() ? *found->as_string() : std::string{};
         };
         recorded c;
         c.name      = string("name");
         c.text      = string("text");
         c.variables = string("variables");
         if (const auto* compiles = item.find("compiles"); compiles && compiles->as_bool())
            c.compiles = *compiles->as_bool();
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
      out.push_back({"rtokens", schema_from(fixture("gql_schema_rtokens.bin")),
                     json_cases(fixture("pql_rust_rtokens.json")), rtokens_handlers()});
      for (const char* model : {"gqlt", "gqls"})
         out.push_back({model, schema_from(fixture(std::string{"pql_cpp_"} + model + "_schema.bin")),
                        tsv_cases(model), cpp_model_handlers()});
      return out;
   }

   // The response data of an answer, when it has the frame of one.
   std::optional<std::span<const char>> data_of(std::span<const char> answer)
   {
      if (answer.size() < 5 || answer[0] != 0)
         return std::nullopt;
      std::size_t length = 0;
      for (std::size_t i = 0; i < 4; ++i)
         length |= std::size_t{static_cast<unsigned char>(answer[1 + i])} << (8 * i);
      if (length > answer.size() - 5)
         return std::nullopt;
      return answer.subspan(5, length);
   }

   struct pql_tally
   {
      tally       data;
      std::size_t answers = 0, read = 0, refused = 0;
   };

   // One answer: its data through both readers, and read_answer over the
   // whole of it against the schema-driven text of the data.
   void same_answer(const corpus& c, const pql::compiled_query& query, const ir::JsonTranscoder& bare,
                    const ir::JsonTranscoder& bound, std::span<const char> answer, pql_tally& t)
   {
      const auto            heap = std::make_unique<char[]>(answer.size() ? answer.size() : 1);
      std::copy(answer.begin(), answer.end(), heap.get());
      std::span<const char> in{heap.get(), answer.size()};
      const auto            data = data_of(in);
      if (data && !data->empty())
      {
         same(c.schema.ir, query.response, bare, nullptr, *data, t.data);
         same(c.schema.ir, query.response, bound, &c.handlers, *data, t.data);
      }
      for (const bool plain : {false, true})
         for (const CustomHandlers* handlers : {&c.handlers, static_cast<const CustomHandlers*>(nullptr)})
         {
            ++t.answers;
            const auto out = pql::read_answer(c.schema, query, in, {handlers, plain});
            ++(out ? t.read : t.refused);
            if (!data || data->empty())
               continue;  // no data to read: nothing of this test's
            std::string text;
            const auto  old = plain ? ir::pssz_to_json(c.schema.ir, query.response, psio::json{}, *data, text,
                                                       nullptr, handlers)
                                    : ir::pssz_to_json(c.schema.ir, query.response, psio::ijson{}, *data, text,
                                                       nullptr, handlers);
            if (old.ok())
            {
               // (still an error when what follows the data is not errors)
               if (out)
               {
                  CHECK(out->starts_with("{\"data\":" + text));
                  const char after = (*out)[8 + text.size()];
                  CHECK((after == '}' || after == ','));
               }
               else
                  CHECK(out.error() == "the answer is not a pql response");
            }
            else
            {
               CHECK(!out.has_value());
               if (!out && out.error() != "the answer is not a pql response")
                  CHECK(out.error() == old.error().what);
            }
         }
   }
}  // namespace

TEST_CASE("pssz transcode: the recorded pql answers read as the schema-driven codec reads them",
          "[pssz][transcode][pql]")
{
   std::mt19937 rng(20261201);
   for (const corpus& c : corpora())
   {
      pql_tally   whole, damaged;
      std::size_t queries = 0, direct_nodes = 0, deferred_nodes = 0, with_deferred = 0, n = 0;
      for (const recorded& r : c.cases)
      {
         if (!r.compiles)
            continue;
         INFO(c.name << ": " << r.name << ": " << r.text);
         pql::compile_options options;
         options.variables = r.variables;
         options.handlers  = &c.handlers;
         const auto query  = pql::compile(c.schema, r.text, options);
         REQUIRE(query.has_value());
         ++queries;
         const ir::JsonTranscoder bare(c.schema.ir, query->response);
         const ir::JsonTranscoder bound(c.schema.ir, query->response, &c.handlers);
         CHECK(!bare.whole_deferred());
         CHECK(!bound.whole_deferred());
         direct_nodes += bound.nodes().first;
         deferred_nodes += bound.nodes().second;
         with_deferred += bound.nodes().second != 0;

         const Bytes answer = from_hex(r.answer);
         same_answer(c, *query, bare, bound, answer, whole);
         // The recorded response, through the reader the query keeps (and
         // again, now that it is kept).
         for (int again = 0; again < 2; ++again)
         {
            const auto response = pql::read_answer(c.schema, *query, answer, {&c.handlers, false});
            REQUIRE(response.has_value());
            CHECK(*response == r.response);
         }
         // (an answer with no data bytes has nothing to prepare a reader for)
         if (const auto data = data_of(answer); data && !data->empty())
            CHECK(query->reader.get() != nullptr);
         // A copy shares the reader and reads the same.
         const pql::compiled_query copy = *query;
         CHECK(copy.reader.get() == query->reader.get());
         CHECK(pql::read_answer(c.schema, copy, answer, {&c.handlers, false}).value_or("") == r.response);

         // Damage: every case of the small corpora, every fifth of the large.
         if (c.cases.size() > 50 && n++ % 5 != 0)
            continue;
         damage(answer, rng,
                [&](std::span<const char> bad) { same_answer(c, *query, bare, bound, bad, damaged); });
         same_answer(c, *query, bare, bound, from_hex(c.cases[rng() % c.cases.size()].answer), damaged);
      }
      CHECK(queries >= 10);
      CHECK(whole.data.accepted >= 2 * queries);  // (some answers have no data)
      CHECK(whole.read == whole.answers);
      CHECK(damaged.data.accepted > 0);
      CHECK(damaged.data.rejected > 0);
      CHECK(damaged.refused > 0);
      WARN(c.name << ": " << queries << " queries (" << with_deferred << " with deferred nodes; " << direct_nodes
                  << " direct nodes, " << deferred_nodes << " deferred); recorded data " << whole.data.accepted
                  << " accepted, " << whole.data.rejected << " refused; damaged data " << damaged.data.accepted
                  << " accepted (" << damaged.data.unknown << " with unknown fields), " << damaged.data.rejected
                  << " refused; damaged answers " << damaged.read << " read, " << damaged.refused << " refused");
   }
}

// Two things the Rust transcoder got wrong, here for every short byte
// string: a text handler does not make its wire type's invalid bytes valid
// (a bool under one is still 0 or 1), and a required field of no bytes (a
// record without members) is there whatever the header says was written.
TEST_CASE("pssz transcode: a bool under a text handler, and a field of no bytes", "[pssz][transcode]")
{
   st::Schema          schema;
   const st::AnyType   boolean = custom("bool", u(1));
   const st::AnyType   empty{st::Struct{{}, {}}};
   const st::AnyType   e1{st::Object{{member("empty", empty)}, {}}};
   const st::AnyType   types[] = {
       custom("Flag", boolean),
       st::AnyType{st::Object{{member("a", custom("Flag", boolean)), member("b", u(8))}, {}}},
       custom("Flag", st::AnyType{st::Struct{{member("n", u(16)), member("on", boolean)}, {}}}),
       custom("Flag", st::AnyType{st::Array{st::Box<st::AnyType>{boolean}, 3}}),
       e1,
       st::AnyType{st::Object{{member("a", u(8)), member("empty", empty)}, {}}},
       st::AnyType{st::Object{{member("empty", empty), member("a", u(8))}, {}}},
       st::AnyType{st::Object{{member("empty", empty), member("more", empty), member("text", option(u(8)))}, {}}},
       st::AnyType{st::Object{{member("text", option(u(8))), member("empty", empty)}, {}}},
       st::AnyType{st::Object{{member("empty", empty), member("list", list(u(8)))}, {}}},
       st::AnyType{st::Object{{member("inner", e1)}, {}}},
   };
   ir::CustomHandlers          handlers;
   ir::CustomHandlers::Handler text;
   text.to_text = [](std::span<const char> bytes, std::string& out) -> psio::codec_status
   {
      out += "flag";
      for (const char b : bytes)
         out += " " + std::to_string(static_cast<unsigned char>(b));
      return psio::codec_ok();
   };
   handlers.add("Flag", std::move(text));

   const unsigned char alphabet[] = {0, 1, 2, 3, 4, 0x80, 0xff};
   std::vector<Bytes>  all{Bytes{}}, last{Bytes{}};
   for (int length = 0; length < 4; ++length)
   {
      std::vector<Bytes> next;
      for (const auto& prefix : last)
         for (const unsigned char b : alphabet)
         {
            Bytes bytes = prefix;
            bytes.push_back(static_cast<char>(b));
            next.push_back(std::move(bytes));
         }
      all.insert(all.end(), next.begin(), next.end());
      last = std::move(next);
   }
   tally t;
   for (const auto& root : types)
   {
      const ir::JsonTranscoder reader(schema, root, &handlers);
      for (const auto& bytes : all)
         same(schema, root, reader, &handlers, bytes, t);
   }
   CHECK(t.accepted > 0);
   CHECK(t.rejected > 0);
}
