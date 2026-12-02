// psio/graphql/pql_client.hpp — a hostile schema with hostile answers.
//
// A client reads a schema and answers written by the same author
// (gofractally/psio#24). The other robustness tests damage one of the two
// against a genuine other; random changes to a schema's bytes mostly fail
// strict validation and test little past it. Here a real schema is decoded,
// its values are changed into things no generated schema says, and it is
// encoded again: well-formed PSSZ that read_schema has to judge. Every
// client entry point is then run on it, with the recorded answers whole,
// truncated, mutated, unrelated and with an error list made for the purpose.
//
// What is required: an answer or an error, in bounded time, with no read
// outside a buffer (run under -fsanitize=address,undefined).

#include <psio/graphql/pql_client.hpp>
#include <psio/json_value.hpp>

#include <catch.hpp>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

namespace
{
   namespace pql = psio::graphql::pql;
   using psio::AnyType;
   namespace st = psio::schema_types;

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

   struct recorded
   {
      std::string name, text, variables, answer;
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
         out.push_back({string("name"), string("text"), string("variables"), string("answer")});
      }
      return out;
   }

   using rng_t = std::mt19937;
   std::uint64_t pick(rng_t& rng, std::initializer_list<std::uint64_t> of)
   {
      return *(of.begin() + rng() % of.size());
   }

   // ── Wire types no generated schema has ──────────────────────────────

   const char* const type_names[] = {"__nope", "A", "B", "C", "S", "T", "R", "O", "L", "V", "N", "E", "W", ""};

   AnyType hostile_type(rng_t& rng, int depth)
   {
      const auto child = [&]() -> AnyType
      {
         if (depth <= 0)
            return rng() % 2 ? AnyType{st::Int{8, false}} : AnyType{st::Type{type_names[rng() % std::size(type_names)]}};
         return hostile_type(rng, depth - 1);
      };
      const auto members = [&](std::size_t most)
      {
         std::vector<st::Member> out;
         const std::size_t       n = rng() % (most + 1);
         for (std::size_t i = 0; i < n; ++i)
            out.push_back(st::Member{rng() % 4 ? "m" + std::to_string(i) : std::string{"m"},
                                     most > 6 ? AnyType{st::Type{type_names[rng() % std::size(type_names)]}} : child(),
                                     {}});
         return out;
      };
      const std::uint64_t counts[] = {0,          1,          2,           255,        256,        65535,
                                      65536,      1u << 21,   0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, std::uint64_t{1} << 32,
                                      std::uint64_t{1} << 62, ~std::uint64_t{0}};
      const auto count = [&] { return counts[rng() % std::size(counts)]; };
      switch (rng() % 18)
      {
         case 0: return st::Type{type_names[rng() % std::size(type_names)]};
         case 1: return st::Array{child(), count()};
         case 2:
         {
            // A product that leaves 64 bits.
            AnyType t = st::Int{64, false};
            for (int i = 0; i < 4; ++i)
               t = st::Array{std::move(t), std::uint64_t{1} << 21};
            return t;
         }
         case 3: return st::List{child()};
         case 4: return st::BoundedList{child(), count()};
         case 5:
         {
            AnyType t = child();
            for (int i = static_cast<int>(rng() % 40); i > 0; --i)
               t = rng() % 2 ? AnyType{st::Option{std::move(t)}} : AnyType{st::List{std::move(t)}};
            return t;
         }
         case 6:
            return st::Int{static_cast<std::uint32_t>(
                              pick(rng, {0, 1, 7, 8, 12, 16, 24, 32, 64, 65, 128, 256, 0x80000000u, 0xFFFFFFFFu})),
                           rng() % 2 == 0};
         case 7:
            return st::Float{static_cast<std::uint32_t>(pick(rng, {0, 5, 8, 11, 15, 0xFFFFFFFFu})),
                             static_cast<std::uint32_t>(pick(rng, {0, 10, 23, 52, 112, 0xFFFFFFFFu}))};
         case 8: return st::Tuple{};
         case 9:
         {
            st::Tuple t;
            for (std::size_t i = rng() % 300; i > 0; --i)
               t.members.emplace_back(AnyType{st::Type{type_names[rng() % std::size(type_names)]}});
            return t;
         }
         case 10: return st::Struct{members(rng() % 8 ? 6 : 300), {}};
         case 11: return st::Object{members(rng() % 8 ? 6 : 300), {}};
         case 12: return st::Variant{members(rng() % 8 ? 4 : 300), {}};
         case 13:
            return st::Custom{child(), rng() % 3 ? std::string{"AccountNumber"} : std::string{"no-such-handler"}};
         case 14: return st::Nested{child()};
         case 15: return st::Resource{};
         case 16:
         {
            st::Enum e;
            e.type = child();
            for (std::size_t i = rng() % 5; i > 0; --i)
               e.members.push_back(st::Enumerator{rng() % 3 ? "e" + std::to_string(i) : std::string{}, count()});
            return e;
         }
         default: return st::Option{child()};
      }
   }

   // Named types that refer to themselves, by value and through a pointer.
   void add_cycles(psio::Schema& ir, rng_t& rng)
   {
      const auto add = [&](const char* name, AnyType type) { ir.types.push_back(st::Member{name, std::move(type), {}}); };
      add("A", st::Type{"A"});
      add("B", st::Type{"C"});
      add("C", st::Type{"B"});
      add("S", st::Struct{{st::Member{"x", AnyType{st::Type{"S"}}, {}}, st::Member{"y", AnyType{st::Int{32, false}}, {}}}, {}});
      add("T", st::Tuple{{AnyType{st::Type{"T"}}, AnyType{st::Type{"T"}}}});
      add("R", st::Array{AnyType{st::Type{"R"}}, 2});
      add("O", st::Option{AnyType{st::Type{"O"}}});
      add("L", st::List{AnyType{st::Type{"L"}}});
      add("V", st::Variant{{st::Member{"a", AnyType{st::Type{"V"}}, {}}, st::Member{"b", AnyType{st::Type{"V"}}, {}}}, {}});
      add("N", st::Nested{AnyType{st::Type{"N"}}});
      add("E", st::Enum{AnyType{st::Type{"E"}}, {}});
      // A type that is small to write and large to expand (the second test
      // case is that alone; PSIO_PQL_HOSTILE_NO_EXPAND leaves it out here).
      static const bool expand = std::getenv("PSIO_PQL_HOSTILE_NO_EXPAND") == nullptr;
      if (expand)
      add("W", st::Tuple{{AnyType{st::Type{"W1"}}, AnyType{st::Type{"W1"}}, AnyType{st::Type{"W1"}}, AnyType{st::Type{"W1"}}}});
      for (int i = 1; expand && i < 12; ++i)
      {
         const std::string next = "W" + std::to_string(i + 1);
         ir.types.push_back(st::Member{
            "W" + std::to_string(i),
            AnyType{st::Tuple{{AnyType{st::Type{next}}, AnyType{st::Type{next}}, AnyType{st::Type{next}}, AnyType{st::Type{next}}}}},
            {}});
      }
      add("W12", st::Int{8, false});
      if (rng() % 3 == 0)
         add("A", st::Int{8, false});  // a name twice
      add("", st::Type{""});
   }

   // ── The positions of a published schema ─────────────────────────────

   void each_field_type(pql::field_type& t, const std::function<void(pql::field_type&)>& f)
   {
      f(t);
      if (auto* o = std::get_if<pql::option_of>(&t.value))
      {
         if (o->type.get())
            each_field_type(*o->type, f);
      }
      else if (auto* l = std::get_if<pql::list_of>(&t.value))
      {
         if (l->type.get())
            each_field_type(*l->type, f);
      }
   }
   void each_field(pql::published_schema& s, const std::function<void(pql::field&)>& f)
   {
      for (auto& object : s.objects)
         for (auto& slot : object.slots)
            if (slot)
               f(*slot);
   }

   const std::uint32_t bad_index[] = {0, 1, 0xFFE, 0xFFF, 0x1000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF};

   std::string mutate(pql::published_schema& s, rng_t& rng)
   {
      const auto chance = [&](unsigned in) { return rng() % in == 0; };
      const auto index  = [&](std::size_t size) -> std::uint32_t
      {
         switch (rng() % 3)
         {
            case 0: return static_cast<std::uint32_t>(size);
            case 1: return static_cast<std::uint32_t>(size + rng() % 3);
            default: return bad_index[rng() % std::size(bad_index)];
         }
      };
      switch (rng() % 22)
      {
         case 0: s.query = index(s.objects.size()); return "query root index";
         case 1: s.mutation = index(s.objects.size()); return "mutation root index";
         case 2:
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (auto* o = std::get_if<pql::object_ref>(&t.value); o && chance(4))
                                                o->index = index(s.objects.size());
                                          });
                       });
            return "object index";
         case 3:
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (auto* u = std::get_if<pql::union_ref>(&t.value); u && chance(2))
                                                u->index = index(s.unions.size());
                                          });
                       });
            return "union index";
         case 4:
            for (auto& u : s.unions)
               for (auto& m : u.members)
                  if (chance(2))
                     m = index(s.objects.size());
            return "union member index";
         case 5:
            for (auto& u : s.unions)
               switch (rng() % 4)
               {
                  case 0: u.members.clear(); break;
                  case 1: u.members.assign(1 + rng() % 70000, static_cast<std::uint32_t>(rng() % (s.objects.size() + 1))); break;
                  case 2: u.members.insert(u.members.end(), u.members.begin(), u.members.end()); break;
                  default: u.name = rng() % 2 ? std::string{} : s.objects[rng() % s.objects.size()].name; break;
               }
            return "union members";
         case 6:
            each_field(s, [&](pql::field& f)
                       {
                          if (!chance(3))
                             return;
                          for (int i = static_cast<int>(1 + rng() % 45); i > 0; --i)
                          {
                             pql::field_type inner = std::move(f.type);
                             if (rng() % 2)
                                f.type.value = pql::option_of{std::move(inner)};
                             else
                                f.type.value = pql::list_of{std::move(inner)};
                          }
                       });
            return "nested option and list";
         case 7:
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (auto* l = std::get_if<pql::leaf_type>(&t.value); l && chance(3))
                                                l->wire = hostile_type(rng, 3);
                                          });
                       });
            add_cycles(s.ir, rng);
            return "leaf wire type";
         case 8:
            for (auto& m : s.ir.types)
               if (chance(3))
                  m.type = hostile_type(rng, 3);
            add_cycles(s.ir, rng);
            return "named wire types";
         case 9:
            s.string = hostile_type(rng, 3);
            add_cycles(s.ir, rng);
            return "string wire type";
         case 10:
            each_field(s, [&](pql::field& f)
                       {
                          for (auto& a : f.args)
                             if (chance(2))
                             {
                                a.type = hostile_type(rng, 3);
                                if (chance(2))
                                   a.optional = !a.optional;
                             }
                       });
            add_cycles(s.ir, rng);
            return "argument wire type";
         case 11:
            each_field(s, [&](pql::field& f)
                       {
                          if (f.args.empty() || !chance(2))
                             return;
                          const pql::argument a = f.args[0];
                          switch (rng() % 4)
                          {
                             case 0: f.args.assign(31 + rng() % 4, a); break;
                             case 1: f.args.assign(1 + rng() % 300, a); break;
                             case 2: f.args.clear(); break;
                             default:
                                for (auto& x : f.args)
                                   x.name = rng() % 2 ? std::string{} : a.name;
                                break;
                          }
                       });
            return "argument lists";
         case 12:
         {
            auto& object = s.objects[rng() % s.objects.size()];
            switch (rng() % 5)
            {
               case 0: object.slots.clear(); break;
               case 1: std::fill(object.slots.begin(), object.slots.end(), std::nullopt); break;
               case 2:
                  if (!object.slots.empty())
                     object.slots.resize(4094 + rng() % 5, object.slots[rng() % object.slots.size()]);
                  break;
               case 3:
                  if (!object.slots.empty())
                     object.slots.resize(1 + rng() % 70000, object.slots[rng() % object.slots.size()]);
                  break;
               default:
                  for (auto& slot : object.slots)
                     if (slot)
                        slot->name = pick(rng, {0, 1}) ? std::string{"__typename"} : std::string{};
                  break;
            }
            return "slots";
         }
         case 13:
            s.objects.clear();
            if (chance(2))
               s.unions.clear();
            return "no objects";
         case 14:
            s.objects.resize(1 + rng() % (s.objects.size()));
            return "fewer objects";
         case 15:
            s.unions.clear();
            return "no unions";
         case 16:
            for (auto& object : s.objects)
               if (chance(2))
                  object.name = rng() % 2 ? std::string{} : s.objects[rng() % s.objects.size()].name;
            return "object names";
         case 17:
            // Every object field an object: itself.
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (std::holds_alternative<pql::leaf_type>(t.value) && chance(2))
                                                t.value = pql::object_ref{static_cast<std::uint32_t>(rng() % s.objects.size())};
                                          });
                       });
            return "leaves made objects";
         case 18:
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (std::holds_alternative<pql::object_ref>(t.value) && chance(2))
                                                t.value = pql::leaf_type{"Int", hostile_type(rng, 2)};
                                             else if (std::holds_alternative<pql::object_ref>(t.value) && !s.unions.empty() &&
                                                      chance(2))
                                                t.value = pql::union_ref{static_cast<std::uint32_t>(rng() % s.unions.size())};
                                          });
                       });
            add_cycles(s.ir, rng);
            return "objects made leaves and unions";
         case 19:
            s.ir.ir_version = rng() % 2 ? std::optional<std::uint32_t>{} : std::optional<std::uint32_t>{rng()};
            return "ir version";
         case 20:
            s.ir.types.clear();
            return "no named types";
         default:
            each_field(s, [&](pql::field& f)
                       {
                          each_field_type(f.type, [&](pql::field_type& t)
                                          {
                                             if (auto* l = std::get_if<pql::leaf_type>(&t.value); l && chance(3))
                                                l->name = pick(rng, {0, 1}) ? std::string{} : std::string{"Query"};
                                          });
                          f.signature = rng();
                       });
            return "leaf names and signatures";
      }
   }

   // ── Running every entry point ───────────────────────────────────────

   struct clock_guard
   {
      const char*                           what;
      const std::string&                    how;
      std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
      static inline double                  worst = 0;
      static inline const char*             worst_what = "";
      static inline std::string             worst_how;
      ~clock_guard()
      {
         const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
         if (s > worst)
         {
            worst      = s;
            worst_what = what;
            worst_how  = how;
         }
         if (s > 2.0)
         {
            std::cerr << "SLOW: " << what << " took " << s << " s on a schema with: " << how << "\n";
            std::abort();
         }
      }
   };

   const char* const standard_introspection =
      "query IntrospectionQuery { __schema { queryType { name } mutationType { name } subscriptionType { name } "
      "types { ...FullType } directives { name description locations args { ...InputValue } } } } "
      "fragment FullType on __Type { kind name description fields(includeDeprecated: true) { name description "
      "args { ...InputValue } type { ...TypeRef } isDeprecated deprecationReason } inputFields { ...InputValue } "
      "interfaces { ...TypeRef } enumValues(includeDeprecated: true) { name description isDeprecated "
      "deprecationReason } possibleTypes { ...TypeRef } } "
      "fragment InputValue on __InputValue { name description type { ...TypeRef } defaultValue } "
      "fragment TypeRef on __Type { kind name ofType { kind name ofType { kind name ofType { kind name ofType { "
      "kind name ofType { kind name ofType { kind name ofType { kind name } } } } } } } }";

   // A value that may be one of `type`: the codec decides. What it encodes
   // is an answer the hostile response type accepts, which is what gets a
   // reader past its first check.
   namespace ir = psio::pssz_ir;
   ir::Value guess(const psio::Schema& schema, const AnyType& type, rng_t& rng, int depth, std::size_t& nodes)
   {
      // The value is this test's, not the codec's: keep it small.
      if (depth > 12 || ++nodes > 4000)
         return ir::Value::none();
      const auto child = [&](const st::Box<AnyType>& box) -> ir::Value
      {
         return box.get() ? guess(schema, *box, rng, depth + 1, nodes) : ir::Value::none();
      };
      const auto record = [&](const std::vector<st::Member>& members) -> ir::Value
      {
         ir::Record out;
         for (std::size_t i = 0; i < members.size() && i < 400; ++i)
            out.emplace_back(members[i].name, child(members[i].type));
         return out;
      };
      const auto sequence = [&](const st::Box<AnyType>& of, std::size_t count) -> ir::Value
      {
         ir::Sequence out;
         for (std::size_t i = 0; i < count; ++i)
            out.push_back(child(of));
         return out;
      };
      return std::visit(
         [&](const auto& t) -> ir::Value
         {
            using T = std::decay_t<decltype(t)>;
            if constexpr (std::is_same_v<T, st::Struct> || std::is_same_v<T, st::Object>)
               return record(t.members);
            else if constexpr (std::is_same_v<T, st::Array>)
               return t.len <= 64 ? sequence(t.type, static_cast<std::size_t>(t.len)) : ir::Value::none();
            else if constexpr (std::is_same_v<T, st::List>)
               return sequence(t.type, rng() % 4);
            else if constexpr (std::is_same_v<T, st::BoundedList>)
               return sequence(t.type, static_cast<std::size_t>(std::min<std::uint64_t>(t.maxCount, rng() % 4)));
            else if constexpr (std::is_same_v<T, st::Option>)
               return rng() % 3 ? ir::Value::some(child(t.type)) : ir::Value::none();
            else if constexpr (std::is_same_v<T, st::Variant>)
            {
               if (t.members.empty())
                  return ir::Value::none();
               const std::size_t at = rng() % t.members.size();
               return ir::Value::variant(at, child(t.members[at].type));
            }
            else if constexpr (std::is_same_v<T, st::Tuple>)
            {
               ir::Sequence out;
               for (std::size_t i = 0; i < t.members.size() && i < 400; ++i)
                  out.push_back(child(t.members[i]));
               return out;
            }
            else if constexpr (std::is_same_v<T, st::Int>)
            {
               const unsigned bits  = t.bits ? std::min<unsigned>(t.bits, 64) : 1;
               const auto     small = static_cast<std::uint64_t>(rng()) >> (bits >= 32 ? 0 : 33 - bits);
               if (t.isSigned)
                  return ir::Signed{static_cast<__int128>(small) * (rng() % 2 && bits > 1 ? -1 : 1) / 2};
               return ir::Unsigned{small};
            }
            else if constexpr (std::is_same_v<T, st::Float>)
               return t.exp == 8 ? ir::Value{static_cast<float>(rng()) / 7.0f} : ir::Value{static_cast<double>(rng()) / 7.0};
            else if constexpr (std::is_same_v<T, st::Nested>)
               return child(t.type);
            else if constexpr (std::is_same_v<T, st::Custom>)
            {
               if (t.id == "bool")
                  return rng() % 2 == 0;
               if (t.id == "utf8" || t.id == "char")
                  return std::string(rng() % 6, 'k');
               if (t.id == "hex")
                  return ir::Bytes(rng() % 6, static_cast<unsigned char>(rng()));
               if (t.id == "bitvector" || t.id == "bitlist")
                  return ir::Bits{ir::Bytes(2, 0x55), 9};
               switch (rng() % 3)
               {
                  case 0: return std::string(rng() % 6, 'k');
                  case 1: return ir::Unsigned{rng() % 1000};
                  default: return child(t.type);
               }
            }
            else if constexpr (std::is_same_v<T, st::Type>)
            {
               const AnyType* named = schema.get(t.type);
               return named ? guess(schema, *named, rng, depth + 1, nodes) : ir::Value::none();
            }
            else if constexpr (std::is_same_v<T, st::Enum>)
               return t.members.empty() ? ir::Value{ir::Unsigned{0}}
                                        : ir::Value{ir::Unsigned{t.members[rng() % t.members.size()].value}};
            else
               return ir::Value::none();
         },
         type.value);
   }

   struct tally
   {
      std::size_t schemas = 0, unencodable = 0, refused = 0, mutants = 0, mutants_read = 0, made = 0, made_read = 0, unchecked = 0, compiled = 0, read = 0, read_ok = 0, sdl = 0;
   };

   void exercise(const pql::published_schema& schema,
                 const std::vector<recorded>&  cases,
                 const std::string&            how,
                 rng_t&                        rng,
                 tally&                        t)
   {
      {
         clock_guard g{"to_sdl", how};
         t.sdl += pql::to_sdl(schema).size();
      }
      {
         clock_guard g{"introspect", how};
         (void)pql::introspect(schema, standard_introspection);
         (void)pql::introspect(schema, "{ __type(name: \"Query\") { name fields { name type { name kind } } } }");
      }
      for (const recorded& r : cases)
      {
         pql::compile_options options;
         options.variables = r.variables;
         std::optional<pql::compiled_query> query;
         {
            clock_guard g{"compile", how};
            if (auto q = pql::compile(schema, r.text, options))
               query.emplace(std::move(*q));
         }
         if (!query)
            continue;
         ++t.compiled;
         {
            clock_guard g{"derive_response", how};
            (void)pql::derive_response(schema, query->pql, query->keys);
         }
         {
            clock_guard g{"to_graphql", how};
            (void)pql::to_graphql(schema, *query);
         }
         const std::vector<char> answer = unhex(r.answer);
         const auto              attempt = [&](std::span<const char> bytes)
         {
            // On the heap at its exact size, so that a read past the end is seen.
            const std::vector<char> exact(bytes.begin(), bytes.end());
            clock_guard             g{"read_answer", how};
            ++t.read;
            const bool plain = (rng() & 1) != 0;
            const auto out   = pql::read_answer(schema, *query, exact, {nullptr, plain});
            if (out)
            {
               ++t.read_ok;
               REQUIRE(out->starts_with("{"));
            }
            if (static const bool log = std::getenv("PSIO_PQL_HOSTILE_LOG") != nullptr; log)
               std::cout << "OUT\t" << how << "\t" << r.name << "\t" << t.read << "\t" << plain << "\t"
                         << (out ? *out : "ERROR " + out.error()) << "\n";
         };
         attempt(answer);
         for (int i = 0; i < 6 && !answer.empty(); ++i)
            attempt(std::span<const char>{answer}.first(rng() % answer.size()));
         for (int i = 0; i < 10 && !answer.empty(); ++i)
         {
            std::vector<char> damaged = answer;
            for (int e = static_cast<int>(1 + rng() % 4); e > 0; --e)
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
         // Data of one fill, at several lengths: counts and offsets that are
         // all zero, all ones, or large.
         for (const unsigned char fill : {0x00, 0xFF, 0x7F, 0x01, 0x80})
         {
            const std::size_t length = pick(rng, {1, 4, 8, 16, 64, 300, 4096});
            std::vector<char> made{0};
            for (int i = 0; i < 4; ++i)
               made.push_back(static_cast<char>((length >> (8 * i)) & 0xFF));
            made.insert(made.end(), length, static_cast<char>(fill));
            const std::vector<pql::field_error> none;
            const std::vector<char>             tail = psio::to_pssz(none);
            made.insert(made.end(), tail.begin(), tail.end());
            attempt(made);
         }
         // The recorded data with an error list whose paths name units and
         // elements that are not there.
         if (answer.size() >= 5 && answer[0] == 0)
         {
            std::size_t length = 0;
            for (int i = 0; i < 4; ++i)
               length |= std::size_t{static_cast<unsigned char>(answer[1 + static_cast<std::size_t>(i)])} << (8 * i);
            if (length <= answer.size() - 5)
            {
               std::vector<pql::field_error> errors;
               for (std::size_t n = 1 + rng() % 4; n > 0; --n)
               {
                  pql::field_error e;
                  e.message = rng() % 2 ? std::string{"x"} : std::string(rng() % 2000, 'm');
                  for (std::size_t p = rng() % 40; p > 0; --p)
                     e.path.push_back(rng() % 3 ? static_cast<std::uint32_t>(rng() % 12) : static_cast<std::uint32_t>(rng()));
                  errors.push_back(std::move(e));
               }
               std::vector<char>       made(answer.begin(), answer.begin() + static_cast<std::ptrdiff_t>(5 + length));
               const std::vector<char> tail = psio::to_pssz(errors);
               made.insert(made.end(), tail.begin(), tail.end());
               attempt(made);
            }
         }
         attempt(unhex(cases[rng() % cases.size()].answer));

         // Answers the response type accepts, and those with a few bytes
         // changed: the readers go as deep as the type does.
         for (int i = 0; i < 4; ++i)
         {
            std::vector<char> data;
            {
               std::size_t     nodes = 0;
               const ir::Value value = guess(schema.ir, query->response, rng, 0, nodes);
               clock_guard     g{"encoding a value of the response type", how};
               if (!ir::encode<0>(schema.ir, query->response, value, data).ok() || data.empty() ||
                   data.size() > 0xFFFFFF)
                  continue;
            }
            ++t.made;
            const auto wrapped = [&](const std::vector<char>& d)
            {
               std::vector<char> out{0};
               for (int b = 0; b < 4; ++b)
                  out.push_back(static_cast<char>((d.size() >> (8 * b)) & 0xFF));
               out.insert(out.end(), d.begin(), d.end());
               const std::vector<char> tail = psio::to_pssz(std::vector<pql::field_error>{});
               out.insert(out.end(), tail.begin(), tail.end());
               return out;
            };
            const std::size_t before = t.read_ok;
            attempt(wrapped(data));
            t.made_read += t.read_ok - before;
            for (int m = 0; m < 8; ++m)
            {
               std::vector<char> damaged = data;
               for (int e = static_cast<int>(1 + rng() % 3); e > 0; --e)
               {
                  const std::size_t at = rng() % damaged.size();
                  switch (rng() % 5)
                  {
                     case 0: damaged[at] = static_cast<char>(rng()); break;
                     case 1: damaged[at] = static_cast<char>(damaged[at] ^ (1 << (rng() % 8))); break;
                     case 2: damaged[at] = static_cast<char>(0xFF); break;
                     case 3: damaged[at] = static_cast<char>(damaged[at] + (rng() % 2 ? 1 : -1)); break;
                     default: damaged[at] = 0; break;
                  }
               }
               if (rng() % 6 == 0)
                  damaged.resize(rng() % (damaged.size() + 1));
               attempt(wrapped(damaged));
            }
         }

         // The compiled query's own bytes changed: what a caller holding a
         // query from elsewhere would hand in.
         for (int i = 0; i < 6; ++i)
         {
            pql::compiled_query other = *query;
            other.reader              = {};
            for (int e = static_cast<int>(1 + rng() % 3); e > 0 && !other.pql.empty(); --e)
               other.pql[rng() % other.pql.size()] = static_cast<char>(rng() % 3 ? rng() : 0xFF);
            if (rng() % 4 == 0)
               other.pql.resize(rng() % (other.pql.size() + 1));
            if (rng() % 4 == 0 && !other.keys.empty())
               other.keys.resize(rng() % other.keys.size());
            clock_guard g{"a changed query", how};
            (void)pql::derive_response(schema, other.pql, other.keys);
            (void)pql::to_graphql(schema, other);
            (void)pql::read_answer(schema, other, answer, {nullptr, false});
         }

         // A query compiled against another schema, its reader with it.
         static std::vector<pql::compiled_query> earlier;
         for (const pql::compiled_query& from : earlier)
         {
            clock_guard g{"a query of another schema", how};
            (void)pql::derive_response(schema, from.pql, from.keys);
            (void)pql::to_graphql(schema, from);
            (void)pql::read_answer(schema, from, answer, {nullptr, false});
         }
         if (rng() % 16 == 0)
         {
            if (earlier.size() >= 6)
               earlier.erase(earlier.begin());
            earlier.push_back(*query);
         }
      }
   }

   std::size_t rounds()
   {
      if (const char* n = std::getenv("PSIO_PQL_HOSTILE_ROUNDS"))
         return static_cast<std::size_t>(std::strtoull(n, nullptr, 10));
      return 400;
   }
}  // namespace

TEST_CASE("pql client: a well-formed hostile schema with hostile answers is an answer or an error",
          "[graphql][pql][client][robust][hostile]")
{
   const std::vector<char> genuine = read(conformance("schema.bin"));
   REQUIRE(!genuine.empty());
   const std::vector<recorded> cases = json_cases(conformance("cases.json"));
   REQUIRE(!cases.empty());

   std::uint32_t seed = 20261201;
   if (const char* s = std::getenv("PSIO_PQL_HOSTILE_SEED"))
      seed = static_cast<std::uint32_t>(std::strtoul(s, nullptr, 10));
   rng_t rng(seed);
   tally t;
   const std::size_t n = rounds();
   // Without exceptions the encoder cannot refuse a schema it will not
   // write, so this build reads the schemas an exceptions build wrote
   // (PSIO_PQL_HOSTILE_DUMP there, PSIO_PQL_HOSTILE_DIR here). A refusal
   // in this build has to be a returned error: codec_abort ends the process.
   const char* const dir = std::getenv("PSIO_PQL_HOSTILE_DIR");
#if !(defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED)
   if (!dir)
   {
      WARN("PSIO_PQL_HOSTILE_DIR is not set: nothing run");
      return;
   }
#endif
   for (std::size_t round = 0; dir && round < n; ++round)
   {
      const std::string       stem  = std::string{dir} + "/" + std::to_string(seed) + "-" + std::to_string(round);
      const std::vector<char> bytes = read(stem + ".bin");
      if (bytes.empty())
      {
         ++t.unencodable;
         continue;
      }
      const std::vector<char> note = read(stem + ".txt");
      const std::string       how{note.begin(), note.end()};
      if (std::getenv("PSIO_PQL_HOSTILE_TRACE"))
         std::cerr << "round " << round << ": " << how << std::endl;
      ++t.schemas;
      auto schema = pql::read_schema(bytes);
      if (!schema)
      {
         ++t.refused;
         continue;
      }
      exercise(*schema, cases, how, rng, t);
   }
#if defined(PSIO_EXCEPTIONS_ENABLED) && PSIO_EXCEPTIONS_ENABLED
   const char* const dump = std::getenv("PSIO_PQL_HOSTILE_DUMP");
   for (std::size_t round = 0; !dir && round < n; ++round)
   {
      auto start = pql::read_schema(genuine);
      REQUIRE(start.has_value());
      pql::published_schema hostile = std::move(*start);
      std::string           how;
      for (int edits = static_cast<int>(1 + rng() % 3); edits > 0; --edits)
      {
         if (hostile.objects.empty())
            break;
         how += mutate(hostile, rng);
         how += "; ";
      }
      if (std::getenv("PSIO_PQL_HOSTILE_TRACE"))
         std::cerr << "round " << round << ": " << how << std::endl;
      // What the encoder will not write (a count past a format limit) an
      // author of bytes cannot write as well-formed PSSZ either.
      std::vector<char> bytes;
      try
      {
         bytes = psio::to_pssz(hostile);
      }
      catch (const std::exception&)
      {
         ++t.unencodable;
         continue;
      }
      ++t.schemas;
      if (dump)
      {
         std::ofstream out(std::string{dump} + "/" + std::to_string(seed) + "-" + std::to_string(round) + ".bin",
                           std::ios::binary);
         out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
         std::ofstream{std::string{dump} + "/" + std::to_string(seed) + "-" + std::to_string(round) + ".txt"} << how;
      }
      std::optional<pql::published_schema> schema;
      {
         clock_guard g{"read_schema", how};
         if (auto s = pql::read_schema(bytes))
            schema.emplace(std::move(*s));
      }
      if (!schema)
      {
         ++t.refused;
         // A schema that was never given to read_schema (one a caller built,
         // or decoded itself): every use still has to hold on its own.
         if (psio::validate_strict<pql::published_schema>(psio::pssz{}, bytes).ok())
         {
            const auto unchecked = psio::from_pssz<pql::published_schema>(bytes);
            ++t.unchecked;
            exercise(unchecked, cases, how + "not checked by read_schema; ", rng, t);
         }
         continue;
      }
      exercise(*schema, cases, how, rng, t);
      schema.reset();

      // The same bytes with a few changed: offsets, counts and variant
      // tags the encoder would not write.
      if (round % 4 == 0)
         for (int m = 0; m < 12; ++m)
         {
            std::vector<char> damaged = bytes;
            for (int e = static_cast<int>(1 + rng() % 3); e > 0; --e)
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
            ++t.mutants;
            std::optional<pql::published_schema> other;
            {
               clock_guard g{"read_schema", how};
               if (auto s = pql::read_schema(damaged))
                  other.emplace(std::move(*s));
            }
            if (!other)
               continue;
            ++t.mutants_read;
            const std::vector<recorded> few{cases[rng() % cases.size()], cases[rng() % cases.size()],
                                            cases[rng() % cases.size()]};
            exercise(*other, few, how + "bytes changed; ", rng, t);
         }
   }
#endif
   std::cerr << "hostile schemas: " << t.schemas << " (" << t.unencodable << " more not encodable), refused by read_schema: " << t.refused
             << " (" << t.unchecked << " of those used unchecked), byte mutants: " << t.mutants << " (" << t.mutants_read
             << " read as schemas), queries compiled: " << t.compiled << ", answers offered: " << t.read << ", read: " << t.read_ok
             << ", answers made for the response type: " << t.made << " (" << t.made_read << " read)"
             << ", slowest call: " << clock_guard::worst << " s (" << clock_guard::worst_what
             << "; " << clock_guard::worst_how << ")\n";
   CHECK(t.schemas + t.unencodable == n);
   CHECK(t.schemas > t.refused);
   CHECK(t.compiled > 0);
   CHECK(t.read > 0);
}

// A named type that refers to the next four times, twelve deep, is 50 names
// to write and 4^12 nodes to expand. Nothing that reads the schema or an
// answer may walk it node by node.
TEST_CASE("pql client: a type that is small to write and large to expand costs what it is written in",
          "[graphql][pql][client][robust][hostile]")
{
   auto start = pql::read_schema(read(conformance("schema.bin")));
   REQUIRE(start.has_value());
   const std::vector<recorded> cases = json_cases(conformance("cases.json"));
   for (const int shape : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
   {
      pql::published_schema hostile = *start;
      for (int i = 0; i < 12; ++i)
      {
         const std::string next = "X" + std::to_string(i + 1);
         const auto        ref  = [&] { return AnyType{st::Type{next}}; };
         AnyType           type;
         switch (shape)
         {
            case 0: type = st::Tuple{{ref(), ref(), ref(), ref()}}; break;
            case 1:
               type = st::Struct{{st::Member{"a", ref(), {}}, st::Member{"b", ref(), {}}, st::Member{"c", ref(), {}},
                                  st::Member{"d", ref(), {}}},
                                 {}};
               break;
            case 2:
               type = st::Variant{{st::Member{"a", ref(), {}}, st::Member{"b", ref(), {}}, st::Member{"c", ref(), {}},
                                   st::Member{"d", ref(), {}}},
                                  {}};
               break;
            case 3: type = st::Tuple{{AnyType{st::Option{ref()}}, AnyType{st::List{ref()}}, ref(), ref()}}; break;
            case 4:
               // Optionals only: what may be empty.
               type = st::Tuple{{AnyType{st::Option{ref()}}, AnyType{st::Option{ref()}}, AnyType{st::Option{ref()}},
                                 AnyType{st::Option{ref()}}}};
               break;
            case 5:
               type = st::Tuple{{AnyType{st::List{ref()}}, AnyType{st::List{ref()}}, AnyType{st::List{ref()}},
                                 AnyType{st::List{ref()}}}};
               break;
            case 6:
               // An object that may grow: members after the first are optional.
               type = st::Object{{st::Member{"a", ref(), {}}, st::Member{"b", AnyType{st::Option{ref()}}, {}},
                                  st::Member{"c", AnyType{st::Option{ref()}}, {}},
                                  st::Member{"d", AnyType{st::Option{ref()}}, {}}},
                                 {}};
               break;
            case 7:
               type = st::Tuple{{AnyType{st::Nested{ref()}}, AnyType{st::Nested{ref()}}, AnyType{st::Nested{ref()}},
                                 AnyType{st::Nested{ref()}}}};
               break;
            case 8:
               type = st::Tuple{{AnyType{st::Array{ref(), 1}}, AnyType{st::Array{ref(), 1}}, AnyType{st::Array{ref(), 0}},
                                 AnyType{st::BoundedList{ref(), 2}}}};
               break;
            case 9:
               type = st::Struct{{st::Member{"a", AnyType{st::Custom{ref(), "no-such-handler"}}, {}},
                                  st::Member{"b", AnyType{st::Custom{ref(), "hex"}}, {}},
                                  st::Member{"c", AnyType{st::Enum{ref(), {}}}, {}}, st::Member{"d", ref(), {}}},
                                 {}};
               break;
            default:
               type = st::Variant{{st::Member{"a", AnyType{st::Option{ref()}}, {}}, st::Member{"b", AnyType{st::List{ref()}}, {}},
                                   st::Member{"c", AnyType{st::Tuple{{ref(), ref()}}}, {}}, st::Member{"d", ref(), {}}},
                                  {}};
               break;
         }
         hostile.ir.types.push_back(st::Member{"X" + std::to_string(i), std::move(type), {}});
      }
      hostile.ir.types.push_back(st::Member{"X12", AnyType{st::Int{8, false}}, {}});
      hostile.string = st::Type{"X0"};
      for (auto& object : hostile.objects)
         for (auto& slot : object.slots)
            if (slot)
            {
               if (auto* leaf = std::get_if<pql::leaf_type>(&slot->type.value))
                  leaf->wire = st::Type{"X0"};
               for (auto& a : slot->args)
                  a.type = st::Type{"X0"};
            }
      const std::vector<char> bytes = psio::to_pssz(hostile);
      if (const char* dump = std::getenv("PSIO_PQL_HOSTILE_DUMP"))
      {
         std::ofstream out(std::string{dump} + "/expand-" + std::to_string(shape) + ".bin", std::ios::binary);
         out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      }
      const std::string how = "a type of 4^12 nodes, shape " + std::to_string(shape);
      std::optional<pql::published_schema> schema;
      {
         clock_guard g{"read_schema", how};
         if (auto s = pql::read_schema(bytes))
            schema.emplace(std::move(*s));
      }
      if (!schema)
         continue;
      rng_t rng(shape);
      tally t;
      exercise(*schema, cases, how, rng, t);
      CHECK(t.read > 0);
   }
}

// A fixed count the schema declares, of elements that take no bytes: nothing
// in the answer stands behind the count, so nothing may be done once per
// element.
TEST_CASE("pql client: a count with no bytes behind it is not counted through",
          "[graphql][pql][client][robust][hostile]")
{
   auto start = pql::read_schema(read(conformance("schema.bin")));
   REQUIRE(start.has_value());
   const std::vector<recorded> cases = json_cases(conformance("cases.json"));
   const std::uint64_t         many  = std::uint64_t{1} << 40;
   const auto                  shape = [&](int which) -> AnyType
   {
      switch (which)
      {
         case 0: return st::Array{AnyType{st::Tuple{}}, many};
         case 1: return st::Array{AnyType{st::Struct{}}, many};
         case 2: return st::Array{AnyType{st::Array{AnyType{st::Int{8, false}}, 0}}, many};
         case 3: return st::Array{AnyType{st::Type{"Z"}}, many};
         case 4: return st::Array{AnyType{st::Array{AnyType{st::Tuple{}}, many}}, many};
         case 5: return st::Tuple{{AnyType{st::Array{AnyType{st::Tuple{}}, many}}, AnyType{st::Int{8, false}}}};
         case 6: return st::List{AnyType{st::Tuple{}}};
         case 7: return st::BoundedList{AnyType{st::Struct{}}, many};
         case 8: return st::Option{AnyType{st::Array{AnyType{st::Tuple{}}, many}}};
         case 9: return st::Array{AnyType{st::Custom{AnyType{st::Tuple{}}, "no-such-handler"}}, many};
         case 10: return st::Array{AnyType{st::Nested{AnyType{st::Tuple{}}}}, std::uint64_t{1} << 20};
         // Each count within a limit of 2^20 for one array; the product is not.
         case 11: return st::Array{AnyType{st::Array{AnyType{st::Struct{}}, std::uint64_t{1} << 20}}, std::uint64_t{1} << 20};
         case 12:
            return st::Array{
               AnyType{st::Array{AnyType{st::Array{AnyType{st::Array{AnyType{st::Struct{}}, 1024}}, 1024}}, 1024}}, 1024};
         default:
         {
            // Many arrays of 2^20 beside each other.
            st::Tuple t;
            for (int i = 0; i < 250; ++i)
               t.members.emplace_back(AnyType{st::Array{AnyType{st::Struct{}}, std::uint64_t{1} << 20}});
            return t;
         }
      }
   };
   for (int which = 0; which <= 13; ++which)
   {
      pql::published_schema hostile = *start;
      hostile.ir.types.push_back(st::Member{"Z", AnyType{st::Tuple{}}, {}});
      hostile.string = shape(which);
      for (auto& object : hostile.objects)
         for (auto& slot : object.slots)
            if (slot)
            {
               if (auto* leaf = std::get_if<pql::leaf_type>(&slot->type.value))
                  leaf->wire = shape(which);
               for (auto& a : slot->args)
                  a.type = shape(which);
            }
      const std::vector<char> bytes = psio::to_pssz(hostile);
      if (const char* dump = std::getenv("PSIO_PQL_HOSTILE_DUMP"))
      {
         std::ofstream out(std::string{dump} + "/count-" + std::to_string(which) + ".bin", std::ios::binary);
         out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      }
      const std::string how = "a count with no bytes behind it, shape " + std::to_string(which);
      if (std::getenv("PSIO_PQL_HOSTILE_TRACE"))
         std::cerr << how << std::endl;
      if (std::getenv("PSIO_PQL_HOSTILE_DUMP_ONLY"))
         continue;
      auto schema = pql::read_schema(bytes);
      if (!schema)
         continue;
      rng_t rng(static_cast<std::uint32_t>(which));
      tally t;
      exercise(*schema, cases, how, rng, t);
   }
}

// The limit is the reader's, not the format's: with it off the same bytes are
// read, with it lower they are refused, and the refusal says which it is.
TEST_CASE("pql client: the zero-size element limit is the reader's to set", "[graphql][pql][client][robust][hostile]")
{
   namespace ir = psio::pssz_ir;
   psio::Schema      schema;
   const AnyType     type = st::Array{AnyType{st::Array{AnyType{st::Struct{}}, 1000}}, 3000};  // 3,000,000 elements
   const std::vector<char> nothing;
   std::string       text;

   // The defaults refuse it, as a refusal and not as malformed bytes.
   auto status = ir::pssz_to_json(schema, type, psio::json{}, nothing, text);
   REQUIRE(!status.ok());
   CHECK(ir::refused_by_read_limits(status));

   // A reader that says so reads it.
   ir::read_limits none = ir::read_limits::none();
   text.clear();
   status = ir::pssz_to_json(schema, type, psio::json{}, nothing, text, nullptr, nullptr, nullptr, &none);
   REQUIRE(status.ok());
   CHECK(text.size() > 9'000'000);
   CHECK(none.zero_size_elements == ir::read_limits::unlimited);

   // One budget across calls: 3,003,000 are asked for (the 3,000 outer
   // elements are zero-size too), twice.
   ir::read_limits budget{5'000'000};
   text.clear();
   REQUIRE(ir::pssz_to_json(schema, type, psio::json{}, nothing, text, nullptr, nullptr, nullptr, &budget).ok());
   CHECK(budget.zero_size_elements == 5'000'000 - 3'003'000);
   text.clear();
   status = ir::pssz_to_json(schema, type, psio::json{}, nothing, text, nullptr, nullptr, nullptr, &budget);
   CHECK(ir::refused_by_read_limits(status));

   // Bytes that are wrong are not a refusal under the limits.
   const std::vector<char> one{0};
   status = ir::pssz_to_json(schema, type, psio::json{}, one, text);
   REQUIRE(!status.ok());
   CHECK(!ir::refused_by_read_limits(status));

   // Through the transcoder and through read_answer's options.
   const ir::JsonTranscoder reader(schema, type, nullptr);
   text.clear();
   CHECK(ir::refused_by_read_limits(reader.transcode(true, nothing, text)));
   none = ir::read_limits::none();
   text.clear();
   CHECK(reader.transcode(true, nothing, text, nullptr, &none).ok());

   // read_answer counts down the caller's object: two answers read under one
   // read_limits share it, and the second is refused when the first used it.
   {
      auto loaded = pql::read_schema(read(conformance("schema.bin")));
      REQUIRE(loaded.has_value());
      pql::published_schema hostile = *loaded;
      const AnyType         empties = st::Array{AnyType{st::Struct{}}, 600};
      for (auto& object : hostile.objects)
         for (auto& slot : object.slots)
            if (slot)
               if (auto* leaf = std::get_if<pql::leaf_type>(&slot->type.value))
                  leaf->wire = empties;
      hostile.string = empties;
      const auto query = pql::compile(hostile, "{ __typename }");
      REQUIRE(query.has_value());
      // The answer: a record of one field that takes no bytes.
      ir::Value      value;
      ir::Record     record;
      ir::Sequence   elements(600, ir::Value{ir::Record{}});
      record.emplace_back(query->keys.at(0), ir::Value{std::move(elements)});
      value = std::move(record);
      std::vector<char> data;
      REQUIRE(ir::encode<0>(hostile.ir, query->response, value, data).ok());
      std::vector<char> answer{0};
      for (int b = 0; b < 4; ++b)
         answer.push_back(static_cast<char>((data.size() >> (8 * b)) & 0xFF));
      answer.insert(answer.end(), data.begin(), data.end());
      const std::vector<char> tail = psio::to_pssz(std::vector<pql::field_error>{});
      answer.insert(answer.end(), tail.begin(), tail.end());

      ir::read_limits shared{1000};
      pql::read_options options;
      options.limits = &shared;
      REQUIRE(pql::read_answer(hostile, *query, answer, options).has_value());
      CHECK(shared.zero_size_elements == 400);
      const auto second = pql::read_answer(hostile, *query, answer, options);
      REQUIRE(!second.has_value());
      CHECK(second.error() == ir::read_limit_message);
      CHECK(shared.zero_size_elements == 400);  // a refused read uses nothing, and is not counted twice
      // Without limits given, each answer has the defaults to itself.
      CHECK(pql::read_answer(hostile, *query, answer).has_value());
      CHECK(pql::read_answer(hostile, *query, answer).has_value());
   }
}

// PSIO_PQL_VERDICTS=<dir>: prints, for every *.bin in the directory, whether
// read_schema reads it. The four clients must agree on every file.
TEST_CASE("pql client: which schemas read_schema reads", "[graphql][pql][client][robust][hostile]")
{
   const char* const dir = std::getenv("PSIO_PQL_VERDICTS");
   if (!dir)
      return;
   std::vector<std::string> names;
   {
      std::ifstream list(std::string{dir} + "/files.txt");
      for (std::string line; std::getline(list, line);)
         if (!line.empty())
            names.push_back(line);
   }
   REQUIRE(!names.empty());
   for (const std::string& name : names)
   {
      const std::vector<char> bytes = read(std::string{dir} + "/" + name);
      std::cout << "VERDICT\t" << name << "\t" << (pql::read_schema(bytes) ? "accept" : "refuse") << "\n";
   }
}

// ── The shared fixtures: conformance/pql/hostile ────────────────────────────
//
// A small set of the schemas above, written once and read by the tests of
// all four clients (this one, rust/psio/tests/graphql_hostile_schema.rs,
// js/src/test/pql-hostile.test.ts, python/tests/test_pql_hostile.py), so
// that each client's suite fails by itself when one of these stops holding.
//
//   manifest.json   schemas: [{file, reads, about}]   reads: whether a client reads the schema at all
//                   budget:  {schema, query, answer, elements}   one answer of `elements` zero-size elements
//
// PSIO_PQL_HOSTILE_FIXTURES=<dir> writes the set (then copy it to
// conformance/pql/hostile); without it the committed set is read.
namespace
{
   std::string hex_of(std::span<const char> bytes)
   {
      std::string out;
      for (unsigned char c : bytes)
      {
         out += "0123456789abcdef"[c >> 4];
         out += "0123456789abcdef"[c & 15];
      }
      return out;
   }

   struct fixture
   {
      std::string           file, about;
      pql::published_schema schema;
   };

   std::vector<fixture> index_fixtures(const pql::published_schema& genuine)
   {
      std::vector<fixture> out;
      const auto add = [&](const char* file, const char* about, const std::function<void(pql::published_schema&)>& change)
      {
         pql::published_schema s = genuine;
         change(s);
         out.push_back({file, about, std::move(s)});
      };
      const auto first_field = [](pql::published_schema& s, const std::function<bool(pql::field&)>& f)
      {
         for (auto& object : s.objects)
            for (auto& slot : object.slots)
               if (slot && f(*slot))
                  return;
         FAIL("the conformance schema has no such field");
      };
      const auto first_type = [&](pql::published_schema& s, const std::function<bool(pql::field_type&)>& f)
      {
         first_field(s, [&](pql::field& field)
                     {
                        bool done = false;
                        each_field_type(field.type, [&](pql::field_type& t) { done = done || f(t); });
                        return done;
                     });
      };
      add("index-query-root.bin", "the query root is one past the objects",
          [](auto& s) { s.query = static_cast<std::uint32_t>(s.objects.size()); });
      add("index-mutation-root.bin", "the mutation root is 0xFFFFFFFF", [](auto& s) { s.mutation = 0xFFFFFFFFu; });
      add("index-object.bin", "a field's object index is one past the objects",
          [&](auto& s)
          {
             first_type(s, [&](pql::field_type& t)
                        {
                           auto* o = std::get_if<pql::object_ref>(&t.value);
                           if (o)
                              o->index = static_cast<std::uint32_t>(s.objects.size());
                           return o != nullptr;
                        });
          });
      add("index-union.bin", "a field's union index is one past the unions",
          [&](auto& s)
          {
             first_type(s, [&](pql::field_type& t)
                        {
                           auto* u = std::get_if<pql::union_ref>(&t.value);
                           if (u)
                              u->index = static_cast<std::uint32_t>(s.unions.size());
                           return u != nullptr;
                        });
          });
      add("index-union-member.bin", "a union member is one past the objects",
          [](auto& s)
          {
             REQUIRE(!s.unions.empty());
             s.unions[0].members.push_back(static_cast<std::uint32_t>(s.objects.size()));
          });
      add("count-union-members.bin", "a union of 256 members (a response names one in 8 bits)",
          [](auto& s)
          {
             REQUIRE(!s.unions.empty());
             s.unions[0].members.assign(256, 0);
          });
      add("count-slots.bin", "an object of 4096 slots (a query names one in 12 bits, 0xFFF being __typename)",
          [](auto& s) { s.objects[0].slots.resize(4096); });
      add("count-arguments.bin", "a field of 33 arguments (a query names one in 5 bits)",
          [&](auto& s)
          {
             first_field(s, [](pql::field& f)
                         {
                            if (f.args.empty())
                               return false;
                            f.args.assign(33, pql::argument{f.args[0]});
                            return true;
                         });
          });
      // (A field type under 64 or more options cannot be written as PSSZ at
      // all: the codec's own depth limit refuses the bytes first, so the
      // clients' check of that nesting has no fixture.)
      // The limits themselves are read.
      add("edge-union-members.bin", "a union of 255 members", [](auto& s)
          {
             REQUIRE(!s.unions.empty());
             s.unions[0].members.assign(255, 0);
          });
      add("edge-slots.bin", "an object of 4095 slots", [](auto& s) { s.objects[0].slots.resize(4095); });
      add("edge-arguments.bin", "a field of 32 arguments",
          [&](auto& s)
          {
             first_field(s, [](pql::field& f)
                         {
                            if (f.args.empty())
                               return false;
                            f.args.assign(32, pql::argument{f.args[0]});
                            return true;
                         });
          });
      return out;
   }
}  // namespace

TEST_CASE("pql client: writes the shared hostile fixtures", "[graphql][pql][client][robust][hostile]")
{
   const char* const out = std::getenv("PSIO_PQL_HOSTILE_FIXTURES");
   if (!out)
      return;
   namespace ir = psio::pssz_ir;
   auto genuine = pql::read_schema(read(conformance("schema.bin")));
   REQUIRE(genuine.has_value());
   const std::string dir{out};
   const auto write = [&](const std::string& file, std::span<const char> bytes)
   {
      std::ofstream f(dir + "/" + file, std::ios::binary);
      f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      REQUIRE(f.good());
   };
   std::string manifest = "{\n  \"schemas\": [\n";
   bool        first    = true;
   const auto  entry    = [&](const std::string& file, bool reads, const std::string& about)
   {
      manifest += std::string{first ? "" : ",\n"} + "    {\"file\": \"" + file + "\", \"reads\": " + (reads ? "true" : "false") +
                  ", \"about\": \"" + about + "\"}";
      first = false;
   };
   for (const fixture& f : index_fixtures(*genuine))
   {
      const std::vector<char> bytes = psio::to_pssz(f.schema);
      write(f.file, bytes);
      entry(f.file, pql::read_schema(bytes).has_value(), f.about);
   }
   // The schemas of the two test cases above, as they wrote them.
   for (const char* stem : {"expand", "count"})
      for (int i = 0;; ++i)
      {
         const std::string       file  = std::string{stem} + "-" + std::to_string(i) + ".bin";
         const std::vector<char> bytes = read(dir + "/" + file);
         if (bytes.empty())
            break;
         entry(file, pql::read_schema(bytes).has_value(),
               std::string{stem} == "expand" ? "a type that is small to write and large to expand"
                                             : "a count of zero-size elements with no bytes behind it");
      }
   manifest += "\n  ],\n";

   // One answer of 600 zero-size elements, for two reads under one budget.
   pql::published_schema hostile = *genuine;
   const AnyType         empties = st::Array{AnyType{st::Struct{}}, 600};
   for (auto& object : hostile.objects)
      for (auto& slot : object.slots)
         if (slot)
            if (auto* leaf = std::get_if<pql::leaf_type>(&slot->type.value))
               leaf->wire = empties;
   hostile.string = empties;
   const auto query = pql::compile(hostile, "{ __typename }");
   REQUIRE(query.has_value());
   ir::Record record;
   record.emplace_back(query->keys.at(0), ir::Value{ir::Sequence(600, ir::Value{ir::Record{}})});
   std::vector<char> data;
   REQUIRE(ir::encode<0>(hostile.ir, query->response, ir::Value{std::move(record)}, data).ok());
   std::vector<char> answer{0};
   for (int b = 0; b < 4; ++b)
      answer.push_back(static_cast<char>((data.size() >> (8 * b)) & 0xFF));
   answer.insert(answer.end(), data.begin(), data.end());
   const std::vector<char> tail = psio::to_pssz(std::vector<pql::field_error>{});
   answer.insert(answer.end(), tail.begin(), tail.end());
   write("budget.bin", psio::to_pssz(hostile));
   manifest += "  \"budget\": {\"schema\": \"budget.bin\", \"query\": \"{ __typename }\", \"answer\": \"" + hex_of(answer) +
               "\", \"elements\": 600}\n}\n";
   write("manifest.json", manifest);
}

TEST_CASE("pql client: the shared hostile fixtures", "[graphql][pql][client][robust][hostile]")
{
   namespace ir = psio::pssz_ir;
   const std::string       dir  = conformance("hostile");
   const std::vector<char> text = read(dir + "/manifest.json");
   REQUIRE(!text.empty());
   psio::json_value manifest;
   REQUIRE(psio::decode_json_checked(psio::json{}, std::span<const char>{text}, manifest).ok());
   const std::vector<recorded> cases = json_cases(conformance("cases.json"));

   const auto* schemas = manifest.find("schemas");
   REQUIRE((schemas && schemas->as_array()));
   std::size_t read_count = 0, refused = 0;
   for (const auto& item : *schemas->as_array())
   {
      const std::string file  = *item.find("file")->as_string();
      const bool        reads = *item.find("reads")->as_bool();
      INFO(file);
      const std::vector<char> bytes = read(dir + "/" + file);
      REQUIRE(!bytes.empty());
      auto schema = pql::read_schema(bytes);
      REQUIRE(schema.has_value() == reads);
      if (!schema)
      {
         ++refused;
         continue;
      }
      ++read_count;
      rng_t rng(7);
      tally t;
      exercise(*schema, cases, file, rng, t);
   }
   CHECK(read_count > 0);
   CHECK(refused > 0);

   // Two answers under one budget.
   const auto* budget = manifest.find("budget");
   REQUIRE(budget);
   auto schema = pql::read_schema(read(dir + "/" + *budget->find("schema")->as_string()));
   REQUIRE(schema.has_value());
   const auto query = pql::compile(*schema, *budget->find("query")->as_string());
   REQUIRE(query.has_value());
   const std::vector<char> answer = unhex(*budget->find("answer")->as_string());
   ir::read_limits         shared{1000};
   pql::read_options       options;
   options.limits = &shared;
   const auto first = pql::read_answer(*schema, *query, answer, options);
   REQUIRE(first.has_value());
   CHECK(shared.zero_size_elements == 400);
   const auto second = pql::read_answer(*schema, *query, answer, options);
   REQUIRE(!second.has_value());
   CHECK(second.error() == ir::read_limit_message);
   CHECK(shared.zero_size_elements == 400);
   CHECK(pql::read_answer(*schema, *query, answer).has_value());
}
