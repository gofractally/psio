// bench_schema_flat — is a flat encoding of the Schema IR worth having?
//
// For several schemas: the size of the IR as PSSZ (`psio::to_pssz(schema)`)
// against the flat form (schema_flat.hpp), and the time from bytes to an
// answer ("what is the type of <Record>.<member>?") through each.
//
//   psio_bench_schema_flat [out_dir]     writes <name>.ir.pssz / <name>.flat
//                                        to out_dir when given (to compress)

#include <psio/pssz.hpp>
#include <psio/schema_builder.hpp>
#include <psio/schema_flat.hpp>
#include <psio/schema_ir.hpp>

#include "shapes.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
   struct schema_case
   {
      std::string  name;
      psio::Schema schema;
      std::string  record, member;  // the lookup that is timed
   };

   template <typename F>
   double ns_per_call(F&& f)
   {
      using clock = std::chrono::steady_clock;
      std::size_t iterations = 1;
      for (;;)
      {
         const auto start = clock::now();
         for (std::size_t i = 0; i < iterations; ++i)
            f();
         const double ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
         if (ns > 2e8)
            return ns / static_cast<double>(iterations);
         iterations *= 4;
      }
   }

   volatile std::size_t sink;

   // IR: decode, then find the record by name, resolve it, find the member.
   std::size_t answer_ir(const psio::Schema& s, const std::string& record, const std::string& member)
   {
      const psio::AnyType* t = s.get(record);
      t                      = t ? t->resolve(s) : nullptr;
      if (!t)
         return 0;
      const std::vector<psio::Member>* members = nullptr;
      if (auto* o = std::get_if<psio::schema_types::Object>(&t->value))
         members = &o->members;
      else if (auto* st = std::get_if<psio::schema_types::Struct>(&t->value))
         members = &st->members;
      if (!members)
         return 0;
      for (std::size_t i = 0; i < members->size(); ++i)
         if ((*members)[i].name == member)
            return i + 1;
      return 0;
   }
   std::size_t answer_flat(const psio::schema_flat::view& v, const std::string& record, const std::string& member)
   {
      const auto named = v.find_named(record);
      if (!named)
         return 0;
      const std::uint16_t node = v.resolve(v.member(*named).type);
      if (node == psio::schema_flat::none)
         return 0;
      const auto m = v.find_member(node, member);
      return m ? *m - v.members_of(node).first + 1u : 0;
   }

   void write(const char* dir, const std::string& name, const char* ext, const std::vector<char>& bytes)
   {
      const std::string path = std::string{dir} + "/" + name + ext;
      if (FILE* f = std::fopen(path.c_str(), "wb"))
      {
         std::fwrite(bytes.data(), 1, bytes.size(), f);
         std::fclose(f);
      }
   }
}  // namespace

int main(int argc, char** argv)
{
   std::vector<schema_case> cases;
   {
      psio::SchemaBuilder b;
      b.insert<Order>();
      cases.push_back({"order", std::move(b).build(), "Order", "items"});
   }
   {
      psio::SchemaBuilder b;
      b.insert<Point>();
      b.insert<NameRecord>();
      b.insert<FlatRecord>();
      b.insert<Record>();
      b.insert<Validator>();
      b.insert<Order>();
      b.insert<ValidatorList>();
      b.insert<OrderBounded>();
      b.insert<ValidatorListBounded>();
      b.insert<OrderDwnc>();
      b.insert<ValidatorListDwnc>();
      b.insert<Deep4Ext>();
      cases.push_back({"bench_shapes", std::move(b).build(), "OrderBounded", "items"});
   }
   {
      psio::SchemaBuilder b;
      b.insert<psio::Schema>();
      cases.push_back({"schema_ir_itself", std::move(b).build(), "Schema", "types"});
   }

   std::printf("%-18s %6s %7s %9s %7s %7s | %11s %11s %9s | %9s %9s\n", "schema", "types", "members",
               "IR pssz B", "flat B", "ratio", "IR decode", "flat open", "speedup", "IR answer", "flat ans");
   for (const schema_case& c : cases)
   {
      const std::vector<char> ir   = psio::to_pssz(c.schema);
      const auto              flat = psio::schema_flat::encode(c.schema);
      if (!flat)
      {
         std::printf("%-18s does not fit the flat form\n", c.name.c_str());
         continue;
      }
      const auto view = psio::schema_flat::view::open(*flat);
      const auto back = view ? psio::schema_flat::to_schema(*view) : std::nullopt;
      if (!back || !(*back == c.schema))
      {
         std::printf("%-18s ROUND TRIP FAILED\n", c.name.c_str());
         return 1;
      }
      const std::size_t want = answer_ir(c.schema, c.record, c.member);
      if (want == 0 || answer_flat(*view, c.record, c.member) != want)
      {
         std::printf("%-18s LOOKUP MISMATCH (%zu)\n", c.name.c_str(), want);
         return 1;
      }
      if (argc > 1)
      {
         write(argv[1], c.name, ".ir.pssz", ir);
         write(argv[1], c.name, ".flat", *flat);
      }

      // bytes → answer, each way (the IR path validates as it decodes; the
      // flat path validates in open).
      const double ir_decode = ns_per_call([&] {
         const auto s = psio::from_pssz<psio::Schema>(std::span<const char>{ir});
         sink         = s.types.size();
      });
      const double flat_open = ns_per_call([&] {
         const auto v = psio::schema_flat::view::open(*flat);
         sink         = v->named_count();
      });
      const psio::Schema decoded   = psio::from_pssz<psio::Schema>(std::span<const char>{ir});
      const double       ir_answer = ns_per_call([&] { sink = answer_ir(decoded, c.record, c.member); });
      const double       flat_answer =
         ns_per_call([&] { sink = answer_flat(*view, c.record, c.member); });

      std::printf("%-18s %6zu %7u %9zu %7zu %6.1fx | %8.0f ns %8.0f ns %8.0fx | %6.0f ns %6.0f ns\n",
                  c.name.c_str(), c.schema.types.size(), view->member_count(), ir.size(), flat->size(),
                  static_cast<double>(ir.size()) / static_cast<double>(flat->size()), ir_decode, flat_open,
                  ir_decode / flat_open, ir_answer, flat_answer);
   }
   return 0;
}
