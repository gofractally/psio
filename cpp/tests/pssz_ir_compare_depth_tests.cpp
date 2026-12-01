// psio::pssz_ir::equivalent / evolves_from on deeply nested and recursive
// types (psio/pssz_ir_compare.hpp). The comparison and the codec walks it
// runs per node (layout, the inferred bound, the key check) keep the nodes
// they are inside of on the heap: the stack a comparison uses does not
// depend on how deep a type nests. A psibase service has 8 KB of stack, and
// a table row such as its own ServiceSchema nests about 13 deep
// (gofractally/psibase#2340).

#include <catch.hpp>

#include <psio/pssz_ir_compare.hpp>
#include <psio/schema_builder.hpp>

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <climits>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace ir = psio::pssz_ir;
namespace st = psio::schema_types;

namespace
{
   st::Box<st::AnyType> boxed(st::AnyType type)
   {
      return st::Box<st::AnyType>{std::move(type)};
   }

   // The ways one level wraps the type beneath it.
   enum class Wrap
   {
      object,   // Object{f: T}                .f
      list,     // List<T>                     []
      option,   // Option<T>                   ?
      variant,  // Variant{a: T, b: u8}        <a>
      tuple,    // Tuple{u32, T}               .1
      map,      // map<u32, T>                 [].1
      nested,   // Nested<T>                   (nested)
      array,    // Array<T, 2>                 []
      record,   // Struct{a: u8, f: T}         .f
      bounded,  // BoundedList<T, 3>           []
   };
   // Every kind of node that holds another.
   const std::vector<Wrap> all_kinds{Wrap::object, Wrap::list,   Wrap::option, Wrap::variant,
                                     Wrap::tuple,  Wrap::map,    Wrap::nested, Wrap::array};
   // Only nodes with an inferred bound: the bound of the root is derived
   // from every level beneath it.
   const std::vector<Wrap> bounded_kinds{Wrap::object, Wrap::bounded, Wrap::option,
                                         Wrap::variant, Wrap::tuple,  Wrap::array};
   // Only fixed-layout nodes: the layout of the root is derived from every
   // level beneath it.
   const std::vector<Wrap> fixed_kinds{Wrap::record, Wrap::array};

   st::AnyType wrap(Wrap kind, st::AnyType inner, std::string& step)
   {
      switch (kind)
      {
         case Wrap::object:
         {
            st::Object o;
            o.members.push_back(st::Member{"f", boxed(std::move(inner)), {}});
            step = ".f";
            return o;
         }
         case Wrap::list:
            step = "[]";
            return st::List{boxed(std::move(inner))};
         case Wrap::option:
            step = "?";
            return st::Option{boxed(std::move(inner))};
         case Wrap::variant:
         {
            st::Variant v;
            v.members.push_back(st::Member{"a", boxed(std::move(inner)), {}});
            v.members.push_back(st::Member{"b", boxed(st::Int{8, false}), {}});
            step = "<a>";
            return v;
         }
         case Wrap::tuple:
         {
            st::Tuple t;
            t.members.push_back(boxed(st::Int{32, false}));
            t.members.push_back(boxed(std::move(inner)));
            step = ".1";
            return t;
         }
         case Wrap::map:
         {
            st::Tuple entry;
            entry.members.push_back(boxed(st::Int{32, false}));
            entry.members.push_back(boxed(std::move(inner)));
            step = "[].1";
            return st::Custom{boxed(st::List{boxed(std::move(entry))}), "map"};
         }
         case Wrap::nested:
            step = "(nested)";
            return st::Nested{boxed(std::move(inner))};
         case Wrap::array:
            step = "[]";
            return st::Array{boxed(std::move(inner)), 2};
         case Wrap::record:
         {
            st::Struct s;
            s.members.push_back(st::Member{"a", boxed(st::Int{8, false}), {}});
            s.members.push_back(st::Member{"f", boxed(std::move(inner)), {}});
            step = ".f";
            return s;
         }
         case Wrap::bounded:
            step = "[]";
            return st::BoundedList{boxed(std::move(inner)), 3};
      }
      return inner;
   }

   struct Deep
   {
      psio::Schema schema;
      std::string  path;  // of the leaf
      // The path of the node `steps` levels beneath the root.
      std::vector<std::string> steps;
      std::string              prefix(std::size_t count) const
      {
         std::string out;
         for (std::size_t i = 0; i < count; ++i)
            out += steps[i];
         return out;
      }
   };
   // A type "Root" of `depth` levels around `leaf`, level i of kind
   // kinds[i % size]. `named`: every level is a named type that refers to
   // the next by name (how SchemaBuilder writes a C++ type); otherwise the
   // levels are one AnyType, each inside the other.
   Deep deep(std::size_t depth, const std::vector<Wrap>& kinds, bool named, st::AnyType leaf)
   {
      Deep out;
      out.steps.resize(depth);
      auto name = [](std::size_t level)
      { return level == 0 ? std::string{"Root"} : "L" + std::to_string(level); };
      st::AnyType type = std::move(leaf);
      if (named)
         out.schema.insert(name(depth), std::move(type));
      for (std::size_t level = depth; level-- > 0;)
      {
         st::AnyType inner = named ? st::AnyType{st::Type{name(level + 1)}} : std::move(type);
         type              = wrap(kinds[level % kinds.size()], std::move(inner), out.steps[level]);
         if (named)
            out.schema.insert(name(level), std::move(type));
      }
      if (!named)
         out.schema.insert("Root", std::move(type));
      out.path = out.prefix(depth);
      return out;
   }
   const st::AnyType u32{st::Int{32, false}};
   const st::AnyType i32{st::Int{32, true}};

   // ── A thread with a small stack ────────────────────────────────────────
   //
   // `work` runs on a thread whose stack is `size` bytes of memory mapped
   // here, with an unreadable page beneath it (running out is a fault, not a
   // silent overwrite). Returns the number of bytes of it the thread used.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||                        \
    __has_feature(memory_sanitizer)
#define PSIO_TEST_SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PSIO_TEST_SANITIZED 1
#endif
#ifdef PSIO_TEST_SANITIZED
   // (a sanitizer's frames and its own use of the stack are several times
   // larger)
   constexpr std::size_t small_stack = 256 * 1024;
#else
   constexpr std::size_t small_stack = 16 * 1024;
#endif

   void* run_work(void* arg)
   {
      (*static_cast<std::function<void()>*>(arg))();
      return nullptr;
   }
   std::size_t on_small_stack(std::function<void()> work, std::size_t size = small_stack)
   {
      const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
      if (size < static_cast<std::size_t>(PTHREAD_STACK_MIN))
         size = static_cast<std::size_t>(PTHREAD_STACK_MIN);
      size             = (size + page - 1) / page * page;
      const auto total = size + page;
      void*      mem   = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      REQUIRE(mem != MAP_FAILED);
      auto* low = static_cast<unsigned char*>(mem) + page;
      std::memset(low, 0xA5, size);
      REQUIRE(mprotect(mem, page, PROT_NONE) == 0);
      pthread_attr_t attr;
      REQUIRE(pthread_attr_init(&attr) == 0);
      REQUIRE(pthread_attr_setstack(&attr, low, size) == 0);
      pthread_t thread;
      REQUIRE(pthread_create(&thread, &attr, run_work, &work) == 0);
      REQUIRE(pthread_join(thread, nullptr) == 0);
      pthread_attr_destroy(&attr);
      // The stack grows down: the lowest byte written is its deepest point.
      std::size_t untouched = 0;
      while (untouched < size && low[untouched] == 0xA5)
         ++untouched;
      munmap(mem, total);
      return size - untouched;
   }
}  // namespace

TEST_CASE("schema comparison: a type nested 13, 64 and 200 deep", "[schema][compare][depth]")
{
   for (std::size_t depth : {13u, 64u, 200u})
      for (bool named : {true, false})
         for (const auto* kinds : {&all_kinds, &bounded_kinds})
         {
            INFO("depth " << depth << (named ? ", named levels" : ", one type")
                          << (kinds == &all_kinds ? ", every kind" : ", bounded kinds"));
            // Two schemas, so nothing compares equal by address.
            const auto a = deep(depth, *kinds, named, u32);
            const auto b = deep(depth, *kinds, named, u32);
            const auto c = deep(depth, *kinds, named, i32);
            for (auto what : {ir::compare::contract, ir::compare::wire})
            {
               CHECK(ir::equivalent(a.schema, "Root", b.schema, "Root", what));
               CHECK(ir::evolves_from(a.schema, "Root", b.schema, "Root", what));
               // A change at the deepest level is found, and where.
               for (bool exact : {true, false})
               {
                  const auto r = exact ? ir::equivalent(a.schema, "Root", c.schema, "Root", what)
                                       : ir::evolves_from(a.schema, "Root", c.schema, "Root", what);
                  CHECK_FALSE(r);
                  CHECK(r.code == "integer-changed");
                  CHECK(r.reason == "the integer type differs (bits or signedness)");
                  CHECK(r.path == a.path);
               }
            }
            std::size_t wa = 0, wc = 0;
            CHECK(ir::auto_width(a.schema, *a.schema.get("Root"), wa).ok());
            CHECK(ir::auto_width(c.schema, *c.schema.get("Root"), wc).ok());
            CHECK(wa == wc);
            CHECK(ir::validate_schema(a.schema).ok());
         }
}

TEST_CASE("schema comparison: nesting past the bound is refused, not followed",
          "[schema][compare][depth]")
{
   // 512 pairs may be inside one another: the leaf of 511 levels is the
   // 512th.
   for (bool named : {true, false})
   {
      INFO((named ? "named levels" : "one type"));
      const auto fits = deep(511, all_kinds, named, u32);
      const auto same = deep(511, all_kinds, named, u32);
      const auto leaf = deep(511, all_kinds, named, i32);
      CHECK(ir::evolves_from(fits.schema, "Root", same.schema, "Root"));
      const auto found = ir::evolves_from(fits.schema, "Root", leaf.schema, "Root");
      CHECK(found.code == "integer-changed");
      CHECK(found.path == fits.path);

      for (std::size_t depth : {512u, 513u, 2000u})
      {
         INFO("depth " << depth);
         const auto a = deep(depth, all_kinds, named, u32);
         const auto b = deep(depth, all_kinds, named, u32);
         for (bool exact : {true, false})
         {
            const auto r = exact ? ir::equivalent(a.schema, "Root", b.schema, "Root")
                                 : ir::evolves_from(a.schema, "Root", b.schema, "Root");
            CHECK_FALSE(r);
            CHECK(r.code == "malformed-schema");
            CHECK(r.reason == "type nesting too deep");
            // Reported at the first pair past the bound.
            CHECK(r.path == a.prefix(512));
            CHECK(std::string{r.status().error().what}.ends_with(": type nesting too deep"));
         }
      }
   }
}

TEST_CASE("schema comparison: fixed layouts and key types have the codec's depth limit",
          "[schema][compare][depth]")
{
   // The layout of a fixed-layout record is derived from all of it: the
   // codec refuses one nested more than its depth limit (64).
   for (bool named : {true, false})
   {
      INFO((named ? "named levels" : "one type"));
      const auto a = deep(60, fixed_kinds, named, u32);
      const auto b = deep(60, fixed_kinds, named, u32);
      const auto c = deep(60, fixed_kinds, named, i32);
      CHECK(ir::equivalent(a.schema, "Root", b.schema, "Root"));
      const auto found = ir::evolves_from(a.schema, "Root", c.schema, "Root");
      CHECK(found.code == "integer-changed");
      CHECK(found.path == a.path);

      const auto deeper = deep(70, fixed_kinds, named, u32);
      const auto r      = ir::evolves_from(deeper.schema, "Root", deeper.schema, "Root");
      CHECK_FALSE(r);
      CHECK(r.code == "malformed-schema");
      CHECK(r.reason == "the first schema: pssz IR: node depth limit exceeded");
      CHECK(r.path == "(root)");
   }
   // The key of a map: tuples inside one another.
   auto keyed = [](std::size_t depth, st::AnyType leaf)
   {
      const std::vector<Wrap> tuples{Wrap::tuple};
      auto                    key = deep(depth, tuples, false, std::move(leaf));
      st::Tuple               entry;
      entry.members.push_back(boxed(st::Type{"Root"}));
      entry.members.push_back(boxed(st::Int{8, false}));
      key.schema.insert("Map", st::Custom{boxed(st::List{boxed(std::move(entry))}), "map"});
      return key;
   };
   {
      const auto a = keyed(60, u32), b = keyed(60, u32), c = keyed(60, i32);
      CHECK(ir::equivalent(a.schema, "Map", b.schema, "Map"));
      const auto found = ir::evolves_from(a.schema, "Map", c.schema, "Map");
      CHECK(found.code == "key-type-changed");
      CHECK(found.reason ==
            "the key type of the map differs: the integer type differs (bits or signedness)");
      CHECK(found.path == "[].0" + a.path);
      const auto deeper = keyed(70, u32);
      const auto r      = ir::evolves_from(deeper.schema, "Map", deeper.schema, "Map");
      CHECK(r.code == "malformed-schema");
      CHECK(r.reason == "the first schema: pssz IR: node depth limit exceeded");
   }
}

namespace
{
   // Tree = {value: u32 | i32, children: List<Tree>, [label: Option<string>]}
   psio::Schema tree(bool is_signed, bool grown)
   {
      psio::Schema s;
      st::Object   node;
      node.members.push_back(st::Member{"value", boxed(st::Int{32, is_signed}), {}});
      node.members.push_back(st::Member{"children", boxed(st::List{boxed(st::Type{"Tree"})}), {}});
      if (grown)
         node.members.push_back(st::Member{
             "label",
             boxed(st::Option{boxed(st::Custom{boxed(st::List{boxed(st::Int{8, false})}), "string"})}),
             {}});
      s.insert("Tree", std::move(node));
      return s;
   }
   // A cycle of `depth` named levels: the innermost one holds a u32 | i32
   // and refers to the root again.
   Deep cycle(std::size_t depth, bool is_signed)
   {
      st::Object last;
      last.members.push_back(st::Member{"x", boxed(st::Int{32, is_signed}), {}});
      last.members.push_back(st::Member{"again", boxed(st::Option{boxed(st::Type{"Root"})}), {}});
      auto out = deep(depth, all_kinds, true, std::move(last));
      out.path += ".x";
      return out;
   }
}  // namespace

TEST_CASE("schema comparison: recursive types", "[schema][compare][depth]")
{
   // A type that refers to itself by name is compared once per pair of
   // nodes: the second time round the pair is taken as compatible.
   CHECK(ir::equivalent(tree(false, false), "Tree", tree(false, false), "Tree"));
   CHECK(ir::evolves_from(tree(false, false), "Tree", tree(false, true), "Tree"));
   auto r = ir::evolves_from(tree(false, true), "Tree", tree(false, false), "Tree");
   CHECK(r.code == "fields-removed");
   CHECK(r.path == "(root)");
   r = ir::evolves_from(tree(false, false), "Tree", tree(true, false), "Tree");
   CHECK(r.code == "integer-changed");
   CHECK(r.path == ".value");

   // The cycle may be long.
   for (std::size_t depth : {13u, 64u, 200u})
   {
      INFO("a cycle of " << depth);
      const auto a = cycle(depth, false), b = cycle(depth, false), c = cycle(depth, true);
      CHECK(ir::equivalent(a.schema, "Root", b.schema, "Root"));
      CHECK(ir::evolves_from(a.schema, "Root", b.schema, "Root"));
      r = ir::evolves_from(a.schema, "Root", c.schema, "Root");
      CHECK(r.code == "integer-changed");
      CHECK(r.path == a.path);
      std::size_t width = 0;
      CHECK(ir::auto_width(a.schema, *a.schema.get("Root"), width).ok());
      CHECK(width == 4);
   }

   // The Schema IR's own type, as SchemaBuilder writes it: recursive through
   // AnyType, and what a psibase table row that holds a schema is.
   const auto one = psio::SchemaBuilder{}.insert<psio::Schema>("Schema").build();
   const auto two = psio::SchemaBuilder{}.insert<psio::Schema>("Schema").build();
   CHECK(ir::validate_schema(one).ok());
   CHECK(ir::equivalent(one, "Schema", two, "Schema"));
   CHECK(ir::evolves_from(one, "Schema", two, "Schema"));
}

TEST_CASE("schema comparison: the stack used does not grow with the nesting",
          "[schema][compare][depth]")
{
   // What a psibase service does when a schema is installed over another
   // (validate, derive the widths, compare), on a thread with a stack of
   // 16 KB: the smallest a thread can have here, twice a service's.
   struct Case
   {
      Deep        a, b, c;
      std::string code_same, code_changed, path_changed, status;
   };
   auto run = [](Case& x)
   {
      return on_small_stack(
          [&]
          {
             auto ok = ir::validate_schema(x.a.schema);
             std::size_t width = 0;
             if (ok.ok())
                ok = ir::auto_width(x.a.schema, *x.a.schema.get("Root"), width);
             x.status = ok.ok() ? "ok" : std::string{ok.error().what};
             const auto same = ir::evolves_from(x.a.schema, "Root", x.b.schema, "Root");
             x.code_same     = same.ok ? "ok" : same.reason;
             const auto changed = ir::equivalent(x.a.schema, "Root", x.c.schema, "Root");
             x.code_changed     = std::string{changed.code};
             x.path_changed     = changed.path;
          });
   };
   auto make = [](std::size_t depth, const std::vector<Wrap>& kinds, bool named)
   { return Case{deep(depth, kinds, named, u32), deep(depth, kinds, named, u32),
                 deep(depth, kinds, named, i32), {}, {}, {}, {}}; };

   for (const auto* kinds : {&all_kinds, &bounded_kinds})
      for (bool named : {true, false})
      {
         INFO((kinds == &all_kinds ? "every kind" : "bounded kinds")
              << (named ? ", named levels" : ", one type"));
         auto shallow = make(13, *kinds, named);
         auto deeper  = make(200, *kinds, named);
         const auto used_13  = run(shallow);
         const auto used_200 = run(deeper);
         for (auto* x : {&shallow, &deeper})
         {
            CHECK(x->status == "ok");
            CHECK(x->code_same == "ok");
            CHECK(x->code_changed == "integer-changed");
            CHECK(x->path_changed == x->a.path);
         }
         // The same stack at 200 levels as at 13 (the allowance is for what
         // the allocator does differently for larger blocks).
         INFO("stack used: " << used_13 << " bytes at 13 levels, " << used_200 << " at 200");
         CHECK(used_200 <= used_13 + 2048);
#ifndef PSIO_TEST_SANITIZED
         CHECK(used_200 < small_stack);
#endif
         WARN("stack used by validate + width + compare, "
              << (kinds == &all_kinds ? "every kind" : "bounded kinds")
              << (named ? ", named levels: " : ", one type: ") << used_13 << " bytes at 13 levels, "
              << used_200 << " bytes at 200");
      }

   // Past the bound: refused on the same stack.
   {
      auto       past = make(2000, all_kinds, true);
      const auto used = run(past);
      CHECK(past.status == "ok");
      CHECK(past.code_same == "type nesting too deep");
      CHECK(past.code_changed == "malformed-schema");
      CHECK(past.path_changed == past.a.prefix(512));
      WARN("stack used to refuse 2000 levels: " << used << " bytes");
   }
   // The codec's own depth limit (fixed layouts), and a long cycle.
   {
      auto       fixed = make(70, fixed_kinds, true);
      const auto used  = run(fixed);
      CHECK(fixed.code_same == "the first schema: pssz IR: node depth limit exceeded");
      CHECK(used < small_stack);
      Case round{cycle(200, false), cycle(200, false), cycle(200, true), {}, {}, {}, {}};
      run(round);
      CHECK(round.status == "ok");
      CHECK(round.code_same == "ok");
      CHECK(round.code_changed == "integer-changed");
      CHECK(round.path_changed == round.a.path);
   }
}
