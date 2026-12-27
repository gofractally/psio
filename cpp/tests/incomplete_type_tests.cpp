// A type that is not complete yet where the library is given it.
//
// Box<T> is there to hold such a type: of two records that refer to each
// other, the first holds the second in a Box. Functions written inside the
// first record assign, compare and allocate that Box where the second
// record is still incomplete. They must compile: this file is the test as
// much as its cases. (A member of a class template that is constexpr is
// instantiated by clang where it is first named, and not at the end of the
// file; one that is not constexpr waits for the type.)
//
// The same of a function that writes a type to a fast_buf_stream above the
// type's definition.

#include <psio/pssz.hpp>
#include <psio/reflect.hpp>
#include <psio/schema_ir.hpp>
#include <psio/stream.hpp>

#include <catch.hpp>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace test_box_incomplete
{
   template <typename T>
   using Box = psio::schema_types::Box<T>;

   struct Expr;
   struct Call
   {
      std::string            fn;
      std::vector<Box<Expr>> args;

      // Expr is not complete in any of these
      void set(std::size_t i, const Box<Expr>& e) { args[i] = e; }
      bool same_args(const Call& o) const { return args == o.args; }
      static bool       same(const Box<Expr>& a, const Box<Expr>& b) { return a == b; }
      static Box<Expr>* copy_of(const Box<Expr>& e) { return new Box<Expr>(e); }
      static Box<Expr>* fresh() { return new Box<Expr>(); }

      friend bool operator==(const Call&, const Call&) = default;
   };
   PSIO_REFLECT(Call, fn, args)

   // a record with a defaulted comparison, compared above Expr too
   struct Pair
   {
      std::vector<Box<Expr>> both;
      friend bool operator==(const Pair&, const Pair&) = default;
   };
   inline bool same_pair(const Pair& a, const Pair& b) { return a == b; }

   struct Expr
   {
      std::int32_t      n = 0;
      std::vector<Call> calls;
      friend bool operator==(const Expr&, const Expr&) = default;
   };
   PSIO_REFLECT(Expr, n, calls)

#if defined(__GNUC__) && !defined(__clang__)
   // A Box made, and a record that holds one copied, above the type's
   // definition. clang takes neither, whatever this library does: the
   // destructor of the std::unique_ptr inside is constexpr.
   struct Leaf;
   inline bool made() { Box<Leaf> b; return b.get() != nullptr; }
   struct Holder
   {
      std::vector<Box<Leaf>> more;
      Holder                 copy() const { return *this; }
   };
   struct Leaf
   {
      std::int32_t v = 5;
   };
#endif
}  // namespace test_box_incomplete

namespace test_stream_incomplete
{
   struct Pod;
   inline void save(psio::fast_buf_stream& s, const Pod& p) { s.put(p); }
   inline void save_raw(psio::fast_buf_stream& s, const Pod& p)
   {
      s.write_raw(p);
      s.rewrite_raw(0, p);
   }
   struct Pod
   {
      std::uint32_t a = 3;
      std::uint32_t b = 4;
   };
}  // namespace test_stream_incomplete

TEST_CASE("incomplete type: a Box assigned, compared and made above its type", "[schema_ir]")
{
   using namespace test_box_incomplete;

   Expr e{1, {Call{"f", {}}}};
   e.calls[0].args.push_back(Box<Expr>{Expr{2, {}}});
   const Expr before = e;

   // assignment is of the value held: the Box of `e` keeps its own
   const Box<Expr> three{Expr{3, {}}};
   e.calls[0].set(0, three);
   CHECK(e.calls[0].args[0]->n == 3);
   CHECK(three->n == 3);
   CHECK(e.calls[0].args[0].get() != three.get());

   CHECK(e.calls[0].same_args(e.calls[0]));
   CHECK(!e.calls[0].same_args(before.calls[0]));
   CHECK(Call::same(three, e.calls[0].args[0]));
   CHECK(!Call::same(three, before.calls[0].args[0]));

   const std::unique_ptr<Box<Expr>> copy{Call::copy_of(three)};
   CHECK((*copy)->n == 3);
   CHECK(copy->get() != three.get());
   const std::unique_ptr<Box<Expr>> fresh{Call::fresh()};
   CHECK((*fresh)->n == 0);

   CHECK(same_pair(Pair{{three}}, Pair{{three}}));
   CHECK(!same_pair(Pair{{three}}, Pair{{}}));

   // a Box is its value on the wire: the bytes of the two records
   const std::vector<char> packed = psio::to_pssz(before);
   CHECK(packed.size() == 45);
   CHECK(psio::from_pssz<Expr>(packed) == before);

#if defined(__GNUC__) && !defined(__clang__)
   CHECK(made());
   Holder h;
   h.more.push_back(Box<Leaf>{Leaf{3}});
   CHECK(h.copy().more[0]->v == 3);
#endif
}

TEST_CASE("incomplete type: a fast_buf_stream given a type above its definition", "[stream]")
{
   using namespace test_stream_incomplete;

   char                  buffer[32] = {};
   psio::fast_buf_stream s(buffer, sizeof(buffer));
   save(s, Pod{});
   CHECK(s.written() == 8);
   save_raw(s, Pod{7, 9});
   CHECK(s.written() == 16);

   // the bytes of each Pod as it lies in memory: the second over the first
   Pod first, second;
   std::memcpy(&first, buffer, sizeof(Pod));
   std::memcpy(&second, buffer + sizeof(Pod), sizeof(Pod));
   CHECK(first.a == 7);
   CHECK(first.b == 9);
   CHECK(second.a == 7);
   CHECK(second.b == 9);
}
