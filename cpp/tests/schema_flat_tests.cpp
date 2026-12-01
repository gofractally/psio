// schema_flat.hpp — the flat encoding of the Schema IR is lossless, is
// smaller than the IR's own PSSZ encoding, and rejects malformed buffers.

#include <psio/pssz.hpp>
#include <psio/schema_builder.hpp>
#include <psio/schema_flat.hpp>
#include <psio/schema_ir.hpp>

#include <catch.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace
{
   struct FlatPoint
   {
      std::uint32_t x, y;
   };
   PSIO_REFLECT(FlatPoint, x, y)
   struct FlatUser
   {
      std::uint64_t                id;
      std::string                  name;
      std::string                  email;
      std::optional<std::uint32_t> age;
      bool                         active;
      std::vector<FlatPoint>       path;
      std::vector<std::uint64_t>   friends;
      std::variant<FlatPoint, std::string> tag;
   };
   PSIO_REFLECT(FlatUser, id, name, email, age, active, path, friends, tag)
   struct FlatRoot
   {
      std::vector<FlatUser> users;
      std::uint64_t         total;
   };
   PSIO_REFLECT(FlatRoot, users, total)

   namespace st = psio::schema_types;

   st::Member member(std::string name, psio::AnyType type, std::vector<psio::Attribute> attributes = {})
   {
      return {std::move(name), st::Box<psio::AnyType>{std::move(type)}, std::move(attributes)};
   }

   // Every IR node and every top-level record, with the values that take
   // the wide forms (a 64-bit length, a 64-bit enumerator, a long string).
   psio::Schema everything()
   {
      psio::Schema s;
      s.package = {"pkg:everything", "1.2.3", {{"stable", std::nullopt}, {"since", "0.1"}}};
      s.insert("U8", st::Int{8, false});
      s.insert("I64", st::Int{64, true});
      s.insert("Huge", st::Int{70000, false});
      s.insert("F64", st::Float{11, 53});
      s.insert("Odd", st::Float{70000, 80000});
      s.insert("Bytes", st::List{psio::AnyType{"U8"}});
      s.insert("Hash", st::Array{psio::AnyType{"U8"}, 32});
      s.insert("Big", st::Array{psio::AnyType{"U8"}, 70000});
      s.insert("Vast", st::Array{psio::AnyType{"U8"}, std::uint64_t{1} << 40});
      s.insert("Few", st::BoundedList{psio::AnyType{"I64"}, 16});
      s.insert("Maybe", st::Option{psio::AnyType{"I64"}});
      s.insert("Pair", st::Tuple{{st::Box<psio::AnyType>{psio::AnyType{"U8"}},
                                  st::Box<psio::AnyType>{psio::AnyType{st::Option{psio::AnyType{"Missing"}}}}}});
      s.insert("Unit", st::Tuple{});
      s.insert("Name", st::Custom{psio::AnyType{"Bytes"}, "string"});
      s.insert("Inner", st::Nested{psio::AnyType{"Rec"}});
      s.insert("Color", st::Enum{psio::AnyType{"U8"}, {{"red", 0}, {"green", 1}, {"blue", 7}}});
      s.insert("Wide", st::Enum{psio::AnyType{"I64"}, {{"lo", 1}, {"hi", std::uint64_t{1} << 50}}});
      s.insert("Rec", st::Object{{member("id", psio::AnyType{"I64"}, {{"field", "4"}}),
                                  member("name", psio::AnyType{"Name"}, {{"lengthBound", "max=32"}}),
                                  member("again", psio::AnyType{"Name"}, {{"lengthBound", "max=32"}}),
                                  member("", psio::AnyType{"Maybe"}),
                                  member("self", st::Option{psio::AnyType{"Rec"}})},
                                 {{"maxDynamicData", "200"}, {"empty", ""}}});
      s.insert("Fixed", st::Struct{{member("a", psio::AnyType{"U8"}), member("b", psio::AnyType{"U8"})}, {}});
      s.insert("Empty", st::Struct{});
      s.insert("Choice", st::Variant{{member("none", st::Tuple{}), member("some", psio::AnyType{"Rec"})},
                                     {{"untagged", std::nullopt}}});
      s.insert("Long", st::Custom{psio::AnyType{"Bytes"}, std::string(300, 'x')});
      st::Func read{"read", {member("len", psio::AnyType{"I64"}, {{"doc", "how many"}})},
                    st::Box<psio::AnyType>{psio::AnyType{"Bytes"}}, {{"cost", "5"}}};
      st::Func close{"close", {}, std::nullopt, {}};
      s.insert("Stream", st::Resource{"stream", {read, close}, {{"owned", std::nullopt}}});
      s.interfaces.push_back({"io", {"Stream", "Rec"}, {read, close, read}, {{"since", "0.1"}}});
      s.interfaces.push_back({"none", {}, {}, {}});
      s.worlds.push_back({"guest", {{"pkg:other", "clock"}}, {"io"}, {{"stable", std::nullopt}}});
      s.uses.push_back({"pkg:other", "clock", "0.2.0", {{"now", std::nullopt}, {"tick", "t"}}});
      s.types.back().attributes = {{"doc", "a stream"}};
      s.ir_version              = 7;
      return s;
   }

   void round_trips(const psio::Schema& s)
   {
      const auto bytes = psio::schema_flat::encode(s);
      REQUIRE(bytes.has_value());
      const auto v = psio::schema_flat::view::open(*bytes);
      REQUIRE(v.has_value());
      const auto back = psio::schema_flat::to_schema(*v);
      REQUIRE(back.has_value());
      CHECK(*back == s);
   }
}  // namespace

TEST_CASE("schema_flat: a reflected schema round-trips", "[schema_flat]")
{
   psio::SchemaBuilder b;
   b.insert<FlatRoot>();
   round_trips(std::move(b).build());
}

TEST_CASE("schema_flat: the schema of the Schema IR round-trips", "[schema_flat]")
{
   psio::SchemaBuilder b;
   b.insert<psio::Schema>();
   round_trips(std::move(b).build());
}

TEST_CASE("schema_flat: every node, attribute and top-level record round-trips", "[schema_flat]")
{
   round_trips(everything());
   round_trips(psio::Schema{});
   psio::Schema unversioned = everything();
   unversioned.ir_version   = std::nullopt;
   round_trips(unversioned);
}

TEST_CASE("schema_flat: lookups read the buffer in place", "[schema_flat]")
{
   psio::SchemaBuilder b;
   b.insert<FlatRoot>();
   const psio::Schema s     = std::move(b).build();
   const auto         bytes = psio::schema_flat::encode(s);
   REQUIRE(bytes.has_value());
   const auto v = psio::schema_flat::view::open(*bytes);
   REQUIRE(v.has_value());

   const auto root = v->find_named("FlatRoot");
   REQUIRE(root.has_value());
   const std::uint16_t root_node = v->resolve(v->member(*root).type);
   REQUIRE(root_node != psio::schema_flat::none);
   const auto users = v->find_member(root_node, "users");
   REQUIRE(users.has_value());
   CHECK_FALSE(v->find_member(root_node, "nobody").has_value());
   CHECK_FALSE(v->find_named("Nobody").has_value());

   // users: a list of the user record; the record has the 8 reflected members.
   std::uint16_t list = v->resolve(v->member(*users).type);
   REQUIRE(v->node(list).k == psio::schema_flat::kind::list);
   const std::uint16_t user = v->resolve(v->node(list).a);
   REQUIRE(user != psio::schema_flat::none);
   CHECK(v->members_of(user).count == 8);
   const auto email = v->find_member(user, "email");
   REQUIRE(email.has_value());
   CHECK(v->str(v->member(*email).name) == "email");
   // name and email have one type expression, so one node.
   CHECK(v->member(*email).type == v->member(*v->find_member(user, "name")).type);
}

TEST_CASE("schema_flat: smaller than the IR's PSSZ encoding", "[schema_flat]")
{
   psio::SchemaBuilder b;
   b.insert<FlatRoot>();
   const psio::Schema s    = std::move(b).build();
   const auto         flat = psio::schema_flat::encode(s);
   REQUIRE(flat.has_value());
   CHECK(flat->size() * 2 < psio::to_pssz(s).size());
}

TEST_CASE("schema_flat: malformed buffers are rejected, never read out of bounds", "[schema_flat]")
{
   const auto bytes = psio::schema_flat::encode(everything());
   REQUIRE(bytes.has_value());

   // Every truncation.
   for (std::size_t n = 0; n < bytes->size(); ++n)
      CHECK_FALSE(psio::schema_flat::view::open(std::span<const char>{bytes->data(), n}).has_value());

   // Every single-byte change: either rejected, or a buffer that still
   // converts (or is refused) without reading outside it. The copy is
   // exactly sized so that the address sanitizer sees an overrun.
   std::size_t accepted = 0;
   for (std::size_t i = 0; i < bytes->size(); ++i)
      for (unsigned char delta : {0x01, 0x80, 0xFF})
      {
         std::vector<char> bad = *bytes;
         bad[i]                = static_cast<char>(static_cast<unsigned char>(bad[i]) ^ delta);
         if (const auto v = psio::schema_flat::view::open(bad))
         {
            ++accepted;
            (void)psio::schema_flat::to_schema(*v);
         }
      }
   CHECK(accepted > 0);

   std::vector<char> extra = *bytes;
   extra.push_back(0);
   CHECK_FALSE(psio::schema_flat::view::open(extra).has_value());
}

TEST_CASE("schema_flat: a schema past the 16-bit limits is refused", "[schema_flat]")
{
   psio::Schema s;
   for (int i = 0; i < 70000; ++i)
      s.types.push_back(member("T" + std::to_string(i), st::Int{8, false}));
   CHECK_FALSE(psio::schema_flat::encode(s).has_value());

   psio::Schema long_names;
   for (int i = 0; i < 300; ++i)
      long_names.types.push_back(member(std::string(250, 'n') + std::to_string(i), st::Int{8, false}));
   CHECK_FALSE(psio::schema_flat::encode(long_names).has_value());
}
