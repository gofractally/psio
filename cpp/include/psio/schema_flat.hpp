#pragma once
//
// psio/schema_flat.hpp — a flat, read-in-place encoding of the Schema IR.
//
// PROTOTYPE. The Schema IR (schema_ir.hpp) is the model; this is one
// encoding of it, built for a schema that is stored beside code and read
// without being decoded: a wasm custom section, a guest with no allocator.
// It is a lossless projection — `to_schema(view)` returns a Schema equal to
// the one `encode` was given — so nothing here defines a type system.
//
//   std::optional<std::vector<char>> bytes = psio::schema_flat::encode(schema);
//   std::optional<psio::schema_flat::view> v = psio::schema_flat::view::open(*bytes);
//   auto user  = v->find_named("User");               // index of a named type
//   auto node  = v->resolve(v->member(*user).type);   // follow Type references
//   auto email = v->find_member(node, "email");       // index of a member
//
// Layout (little-endian; every reference is a 16-bit index or offset):
//
//   header   32 bytes: magic "PSFL", version, flags, the counts below, the
//            aux index of the top record, the IR version
//   nodes    4 bytes each: kind:u8 flags:u8 a:u16. One node per distinct
//            type expression (identical expressions share a node). Children
//            always have a smaller index than their parent.
//   members  4 bytes each: name:u16 type:u16. Members [0, named_count) are
//            `Schema::types`; a record's members are one contiguous run.
//   attrs    4 bytes each: name:u16 value:u16 (0xFFFF: no value). Identical
//            attribute lists share one run.
//   funcs    8 bytes each: name:u16 first_param:u16 param_count:u16 result:u16
//   member_attrs, func_attrs
//            6 bytes each: index:u16 first_attr:u16 count:u16, sorted by
//            index. Only members / funcs that have attributes appear.
//   aux      u16 words: the operands a node does not have room for, and the
//            package / interface / world / use records
//   strings  one pool, each string stored once: a length byte (255: a u32
//            length follows) and the bytes. A string id is its offset.
//
// `encode` returns nullopt for a schema that does not fit 16-bit indices
// (65 534 nodes, members, aux words or string bytes).
//
// `view::open` checks every index and offset once; after it the accessors
// read without checks. A buffer that `open` accepts cannot make `to_schema`
// read out of bounds; a reference cycle through a resource's methods makes
// it return nullopt (depth limit), never recurse without end.

#include <psio/schema_ir.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace psio::schema_flat
{
   inline constexpr char          magic[4]       = {'P', 'S', 'F', 'L'};
   inline constexpr std::uint8_t  format_version = 1;
   inline constexpr std::uint16_t none           = 0xFFFF;
   inline constexpr std::size_t   header_size    = 32;
   inline constexpr int           max_depth      = 256;

   enum class kind : std::uint8_t
   {
      struct_ = 1,   // aux: member_count first_member [attr_count first_attr]   flags&1: has attrs
      object,        // as struct_
      array,         // aux: elem len[1|2|4 words]                              flags: 0|1|2
      list,          // a: elem
      bounded_list,  // as array (len is maxCount)
      option,        // a: elem
      variant,       // as struct_
      tuple,         // aux: count elem...
      int_,          // a: bits, flags&1: signed (flags&2: aux: bits lo hi)
      float_,        // aux: exp lo hi, mantissa lo hi
      nested,        // a: elem
      custom,        // aux: elem id
      resource,      // aux: name func_count first_func attr_count first_attr
      type,          // a: index of the named type (flags&1: a is the name; no such type)
      enum_,         // aux: underlying count (name value)...   flags&1: value is 4 words
   };

   struct node_t
   {
      kind          k;
      std::uint8_t  flags;
      std::uint16_t a;
   };
   struct member_t
   {
      std::uint16_t name, type;
   };
   struct attr_t
   {
      std::uint16_t name, value;
   };
   struct func_t
   {
      std::uint16_t name, first_param, param_count, result;
   };
   struct range_t
   {
      std::uint16_t first = 0, count = 0;
   };

   namespace detail
   {
      inline std::uint16_t rd16(const std::uint8_t* p) noexcept
      {
         return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
      }
      inline std::uint32_t rd32(const std::uint8_t* p) noexcept
      {
         return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
      }
      template <typename Bytes>
      void put16(Bytes& out, std::uint16_t v)
      {
         out.push_back(static_cast<typename Bytes::value_type>(v & 0xFF));
         out.push_back(static_cast<typename Bytes::value_type>(v >> 8));
      }
      inline bool is_record(kind k) noexcept
      {
         return k == kind::struct_ || k == kind::object || k == kind::variant;
      }
   }  // namespace detail

   // ── view ────────────────────────────────────────────────────────────
   class view
   {
     public:
      // Checks the whole buffer. nullopt: not a flat schema, or malformed.
      static std::optional<view> open(std::span<const char> bytes) noexcept;

      std::uint16_t node_count() const noexcept { return n_nodes_; }
      std::uint16_t member_count() const noexcept { return n_members_; }
      std::uint16_t named_count() const noexcept { return n_named_; }
      std::uint16_t func_count() const noexcept { return n_funcs_; }
      std::uint16_t top() const noexcept { return top_; }
      std::optional<std::uint32_t> ir_version() const noexcept
      {
         return has_ir_version_ ? std::optional<std::uint32_t>{ir_version_} : std::nullopt;
      }

      node_t node(std::uint16_t i) const noexcept
      {
         const std::uint8_t* p = nodes_ + 4u * i;
         return {static_cast<kind>(p[0]), p[1], detail::rd16(p + 2)};
      }
      member_t member(std::uint16_t i) const noexcept
      {
         const std::uint8_t* p = members_ + 4u * i;
         return {detail::rd16(p), detail::rd16(p + 2)};
      }
      attr_t attr(std::uint16_t i) const noexcept
      {
         const std::uint8_t* p = attrs_ + 4u * i;
         return {detail::rd16(p), detail::rd16(p + 2)};
      }
      func_t func(std::uint16_t i) const noexcept
      {
         const std::uint8_t* p = funcs_ + 8u * i;
         return {detail::rd16(p), detail::rd16(p + 2), detail::rd16(p + 4), detail::rd16(p + 6)};
      }
      std::uint16_t aux(std::size_t i) const noexcept { return detail::rd16(aux_ + 2 * i); }

      std::string_view str(std::uint16_t id) const noexcept
      {
         const std::uint8_t* p   = strings_ + id;
         std::size_t         len = *p++;
         if (len == 255)
         {
            len = detail::rd32(p);
            p += 4;
         }
         return {reinterpret_cast<const char*>(p), len};
      }

      range_t member_attrs(std::uint16_t member_index) const noexcept
      {
         return sparse(mattrs_, n_mattrs_, member_index);
      }
      range_t func_attrs(std::uint16_t func_index) const noexcept
      {
         return sparse(fattrs_, n_fattrs_, func_index);
      }

      // Members of a struct / object / variant node.
      range_t members_of(std::uint16_t node_index) const noexcept
      {
         const node_t n = node(node_index);
         if (!detail::is_record(n.k))
            return {};
         return {aux(n.a + 1u), aux(n.a)};
      }

      // Index (into members) of the named type `name`.
      std::optional<std::uint16_t> find_named(std::string_view name) const noexcept
      {
         for (std::uint16_t i = 0; i < n_named_; ++i)
            if (str(member(i).name) == name)
               return i;
         return std::nullopt;
      }
      // Index (into members) of the member `name` of a record node.
      std::optional<std::uint16_t> find_member(std::uint16_t node_index, std::string_view name) const noexcept
      {
         const range_t r = members_of(node_index);
         for (std::uint16_t i = 0; i < r.count; ++i)
            if (str(member(static_cast<std::uint16_t>(r.first + i)).name) == name)
               return static_cast<std::uint16_t>(r.first + i);
         return std::nullopt;
      }
      // Follows Type references to the node they name. `none`: a reference
      // to a type the schema does not have, or references that only name
      // each other.
      std::uint16_t resolve(std::uint16_t node_index) const noexcept
      {
         for (std::uint32_t hops = 0; hops <= n_named_; ++hops)
         {
            const node_t n = node(node_index);
            if (n.k != kind::type)
               return node_index;
            if (n.flags & 1)
               return none;
            node_index = member(n.a).type;
         }
         return none;
      }

     private:
      range_t sparse(const std::uint8_t* table, std::uint16_t count, std::uint16_t index) const noexcept
      {
         std::uint32_t lo = 0, hi = count;
         while (lo < hi)
         {
            const std::uint32_t mid = (lo + hi) / 2;
            const std::uint16_t at  = detail::rd16(table + 6u * mid);
            if (at == index)
               return {detail::rd16(table + 6u * mid + 2), detail::rd16(table + 6u * mid + 4)};
            if (at < index)
               lo = mid + 1;
            else
               hi = mid;
         }
         return {};
      }

      const std::uint8_t *nodes_ = nullptr, *members_ = nullptr, *attrs_ = nullptr, *funcs_ = nullptr,
                         *mattrs_ = nullptr, *fattrs_ = nullptr, *aux_ = nullptr, *strings_ = nullptr;
      std::uint16_t n_nodes_ = 0, n_members_ = 0, n_named_ = 0, n_attrs_ = 0, n_funcs_ = 0, n_mattrs_ = 0,
                    n_fattrs_ = 0, n_aux_ = 0, top_ = 0, n_strings_ = 0;
      bool          has_ir_version_ = false;
      std::uint32_t ir_version_     = 0;
   };

   inline std::optional<view> view::open(std::span<const char> bytes) noexcept
   {
      using detail::rd16;
      const auto* d = reinterpret_cast<const std::uint8_t*>(bytes.data());
      if (bytes.size() < header_size || std::memcmp(d, magic, 4) != 0 || d[4] != format_version || d[5] > 1 ||
          rd16(d + 26) != 0)
         return std::nullopt;
      view v;
      v.has_ir_version_ = d[5] & 1;
      v.n_nodes_        = rd16(d + 6);
      v.n_members_      = rd16(d + 8);
      v.n_named_        = rd16(d + 10);
      v.n_attrs_        = rd16(d + 12);
      v.n_funcs_        = rd16(d + 14);
      v.n_mattrs_       = rd16(d + 16);
      v.n_fattrs_       = rd16(d + 18);
      v.n_aux_          = rd16(d + 20);
      v.top_            = rd16(d + 22);
      v.n_strings_      = rd16(d + 24);
      v.ir_version_     = detail::rd32(d + 28);
      if (!v.has_ir_version_ && v.ir_version_ != 0)
         return std::nullopt;

      std::size_t at = header_size;
      v.nodes_       = d + at, at += 4u * v.n_nodes_;
      v.members_     = d + at, at += 4u * v.n_members_;
      v.attrs_       = d + at, at += 4u * v.n_attrs_;
      v.funcs_       = d + at, at += 8u * v.n_funcs_;
      v.mattrs_      = d + at, at += 6u * v.n_mattrs_;
      v.fattrs_      = d + at, at += 6u * v.n_fattrs_;
      v.aux_         = d + at, at += 2u * v.n_aux_;
      v.strings_     = d + at, at += v.n_strings_;
      if (at != bytes.size() || v.n_named_ > v.n_members_)
         return std::nullopt;

      const auto S = [&](std::uint16_t id) {
         if (id >= v.n_strings_)
            return false;
         std::size_t len = v.strings_[id], head = 1;
         if (len == 255)
         {
            if (id + 5u > v.n_strings_)
               return false;
            len  = detail::rd32(v.strings_ + id + 1);
            head = 5;
         }
         return len <= v.n_strings_ && id + head + len <= v.n_strings_;
      };
      const auto AX = [&](std::size_t i, std::size_t n) { return i + n <= v.n_aux_; };
      const auto AR = [&](std::size_t count, std::size_t first) { return first + count <= v.n_attrs_; };
      const auto MR = [&](std::size_t first, std::size_t count) { return first + count <= v.n_members_; };
      const auto FR = [&](std::size_t first, std::size_t count) { return first + count <= v.n_funcs_; };

      for (std::uint32_t i = 0; i < v.n_nodes_; ++i)
      {
         const node_t        n = v.node(static_cast<std::uint16_t>(i));
         const std::uint16_t a = n.a;
         switch (n.k)
         {
            case kind::struct_:
            case kind::object:
            case kind::variant:
            {
               if (n.flags > 1 || !AX(a, n.flags ? 4 : 2) || !MR(v.aux(a + 1u), v.aux(a)))
                  return std::nullopt;
               for (std::uint32_t m = 0; m < v.aux(a); ++m)
                  if (v.member(static_cast<std::uint16_t>(v.aux(a + 1u) + m)).type >= i)
                     return std::nullopt;
               if (n.flags && (!AR(v.aux(a + 2u), v.aux(a + 3u)) || v.aux(a + 2u) == 0))
                  return std::nullopt;
               break;
            }
            case kind::list:
            case kind::option:
            case kind::nested:
               if (n.flags != 0 || a >= i)
                  return std::nullopt;
               break;
            case kind::array:
            case kind::bounded_list:
               if (n.flags > 2 || !AX(a, 1u + (1u << n.flags)) || v.aux(a) >= i)
                  return std::nullopt;
               break;
            case kind::tuple:
               if (n.flags != 0 || !AX(a, 1) || !AX(a, 1u + v.aux(a)))
                  return std::nullopt;
               for (std::uint32_t e = 0; e < v.aux(a); ++e)
                  if (v.aux(a + 1u + e) >= i)
                     return std::nullopt;
               break;
            case kind::int_:
               if (n.flags > 3 || ((n.flags & 2) && !AX(a, 2)))
                  return std::nullopt;
               break;
            case kind::float_:
               if (n.flags != 0 || !AX(a, 4))
                  return std::nullopt;
               break;
            case kind::custom:
               if (n.flags != 0 || !AX(a, 2) || v.aux(a) >= i || !S(v.aux(a + 1u)))
                  return std::nullopt;
               break;
            case kind::resource:
               if (n.flags != 0 || !AX(a, 5) || !S(v.aux(a)) || !FR(v.aux(a + 2u), v.aux(a + 1u)) ||
                   !AR(v.aux(a + 3u), v.aux(a + 4u)))
                  return std::nullopt;
               break;
            case kind::type:
               if (n.flags > 1 || ((n.flags & 1) ? !S(a) : a >= v.n_named_))
                  return std::nullopt;
               break;
            case kind::enum_:
            {
               if (n.flags > 1 || !AX(a, 2) || v.aux(a) >= i)
                  return std::nullopt;
               const std::size_t per = n.flags ? 5 : 2, count = v.aux(a + 1u);
               if (!AX(a, 2 + count * per))
                  return std::nullopt;
               for (std::size_t e = 0; e < count; ++e)
                  if (!S(v.aux(a + 2 + e * per)))
                     return std::nullopt;
               break;
            }
            default:
               return std::nullopt;
         }
      }
      for (std::uint32_t i = 0; i < v.n_members_; ++i)
      {
         const member_t m = v.member(static_cast<std::uint16_t>(i));
         if (!S(m.name) || m.type >= v.n_nodes_)
            return std::nullopt;
      }
      for (std::uint32_t i = 0; i < v.n_attrs_; ++i)
      {
         const attr_t a = v.attr(static_cast<std::uint16_t>(i));
         if (!S(a.name) || (a.value != none && !S(a.value)))
            return std::nullopt;
      }
      for (std::uint32_t i = 0; i < v.n_funcs_; ++i)
      {
         const func_t f = v.func(static_cast<std::uint16_t>(i));
         if (!S(f.name) || !MR(f.first_param, f.param_count) || (f.result != none && f.result >= v.n_nodes_))
            return std::nullopt;
      }
      const auto sparse_ok = [&](const std::uint8_t* table, std::uint16_t count, std::uint16_t limit) {
         std::int32_t last = -1;
         for (std::uint32_t i = 0; i < count; ++i)
         {
            const std::uint16_t index = rd16(table + 6u * i);
            if (index >= limit || index <= last || rd16(table + 6u * i + 4) == 0 ||
                !AR(rd16(table + 6u * i + 4), rd16(table + 6u * i + 2)))
               return false;
            last = index;
         }
         return true;
      };
      if (!sparse_ok(v.mattrs_, v.n_mattrs_, v.n_members_) || !sparse_ok(v.fattrs_, v.n_fattrs_, v.n_funcs_))
         return std::nullopt;

      // The top record and the records it names.
      const auto strings = [&](std::size_t at_, std::size_t count) {
         if (!AX(at_, count))
            return false;
         for (std::size_t i = 0; i < count; ++i)
            if (!S(v.aux(at_ + i)))
               return false;
         return true;
      };
      std::size_t t = v.top_;
      if (!AX(t, 5) || !S(v.aux(t)) || !S(v.aux(t + 1)) || !AR(v.aux(t + 2), v.aux(t + 3)))
         return std::nullopt;
      const std::size_t n_ifaces = v.aux(t + 4);
      t += 5;
      if (!AX(t, n_ifaces + 1))
         return std::nullopt;
      for (std::size_t i = 0; i < n_ifaces; ++i)
      {
         const std::size_t r = v.aux(t + i);
         if (!AX(r, 6) || !S(v.aux(r)) || !AR(v.aux(r + 1), v.aux(r + 2)) || !FR(v.aux(r + 4), v.aux(r + 3)) ||
             !strings(r + 6, v.aux(r + 5)))
            return std::nullopt;
      }
      t += n_ifaces;
      const std::size_t n_worlds = v.aux(t);
      t += 1;
      if (!AX(t, n_worlds + 1))
         return std::nullopt;
      for (std::size_t i = 0; i < n_worlds; ++i)
      {
         const std::size_t r = v.aux(t + i);
         if (!AX(r, 4) || !S(v.aux(r)) || !AR(v.aux(r + 1), v.aux(r + 2)))
            return std::nullopt;
         const std::size_t imports = v.aux(r + 3);
         if (!strings(r + 4, 2 * imports) || !AX(r + 4 + 2 * imports, 1) ||
             !strings(r + 5 + 2 * imports, v.aux(r + 4 + 2 * imports)))
            return std::nullopt;
      }
      t += n_worlds;
      const std::size_t n_uses = v.aux(t);
      t += 1;
      if (!AX(t, n_uses))
         return std::nullopt;
      for (std::size_t i = 0; i < n_uses; ++i)
      {
         const std::size_t r = v.aux(t + i);
         if (!strings(r, 3) || !AX(r, 4) || !AX(r + 4, 2u * v.aux(r + 3)))
            return std::nullopt;
         for (std::size_t item = 0; item < v.aux(r + 3); ++item)
         {
            const std::uint16_t alias = v.aux(r + 5 + 2 * item);
            if (!S(v.aux(r + 4 + 2 * item)) || (alias != none && !S(alias)))
               return std::nullopt;
         }
      }
      return v;
   }

   // ── encode ──────────────────────────────────────────────────────────
   namespace detail
   {
      class builder
      {
        public:
         explicit builder(const Schema& schema) : s_(schema) {}

         std::optional<std::vector<char>> run()
         {
            const std::size_t named = s_.types.size();
            if (named >= none)
               return std::nullopt;
            for (std::size_t i = 0; i < named; ++i)
               named_.emplace(std::string_view{s_.types[i].name}, static_cast<std::uint16_t>(i));
            members_.assign(4 * named, 0);
            for (std::size_t i = 0; i < named; ++i)
            {
               const Member&       m    = s_.types[i];
               const std::uint16_t type = lower(*m.type), name = str(m.name);
               members_[4 * i]          = static_cast<std::uint8_t>(name & 0xFF);
               members_[4 * i + 1]      = static_cast<std::uint8_t>(name >> 8);
               members_[4 * i + 2]      = static_cast<std::uint8_t>(type & 0xFF);
               members_[4 * i + 3]      = static_cast<std::uint8_t>(type >> 8);
               const range_t at         = attr_run(m.attributes);
               if (at.count)
                  mattrs_.push_back({static_cast<std::uint16_t>(i), at.first, at.count});
            }

            std::vector<std::uint16_t> ifaces, worlds, uses;
            for (const Interface& in : s_.interfaces)
            {
               const range_t              fn = lower_funcs(in.funcs), at = attr_run(in.attributes);
               std::vector<std::uint16_t> r{str(in.name), at.count,   at.first,
                                            fn.count,     fn.first,   count(in.type_names.size())};
               for (const std::string& n : in.type_names)
                  r.push_back(str(n));
               ifaces.push_back(record(r));
            }
            for (const World& w : s_.worlds)
            {
               const range_t              at = attr_run(w.attributes);
               std::vector<std::uint16_t> r{str(w.name), at.count, at.first, count(w.imports.size())};
               for (const UseRef& u : w.imports)
                  r.push_back(str(u.package)), r.push_back(str(u.interface_name));
               r.push_back(count(w.exports.size()));
               for (const std::string& e : w.exports)
                  r.push_back(str(e));
               worlds.push_back(record(r));
            }
            for (const Use& u : s_.uses)
            {
               std::vector<std::uint16_t> r{str(u.package), str(u.interface_name), str(u.version),
                                            count(u.items.size())};
               for (const UseItem& item : u.items)
                  r.push_back(str(item.name)), r.push_back(item.alias ? str(*item.alias) : none);
               uses.push_back(record(r));
            }
            const range_t              at = attr_run(s_.package.attributes);
            std::vector<std::uint16_t> top{str(s_.package.name), str(s_.package.version), at.count, at.first};
            top.push_back(count(ifaces.size()));
            top.insert(top.end(), ifaces.begin(), ifaces.end());
            top.push_back(count(worlds.size()));
            top.insert(top.end(), worlds.begin(), worlds.end());
            top.push_back(count(uses.size()));
            top.insert(top.end(), uses.begin(), uses.end());
            const std::uint16_t top_at = record(top);

            const auto by_index = [](const sparse& l, const sparse& r) { return l.index < r.index; };
            std::sort(mattrs_.begin(), mattrs_.end(), by_index);
            std::sort(fattrs_.begin(), fattrs_.end(), by_index);

            if (!ok_ || nodes_.size() / 4 >= none || members_.size() / 4 >= none || attrs_.size() / 4 >= none ||
                funcs_.size() / 8 >= none || mattrs_.size() >= none || fattrs_.size() >= none ||
                aux_.size() >= none || strings_.size() >= none)
               return std::nullopt;

            std::vector<char> out;
            out.insert(out.end(), magic, magic + 4);
            out.push_back(static_cast<char>(format_version));
            out.push_back(static_cast<char>(s_.ir_version ? 1 : 0));
            put16(out, static_cast<std::uint16_t>(nodes_.size() / 4));
            put16(out, static_cast<std::uint16_t>(members_.size() / 4));
            put16(out, static_cast<std::uint16_t>(named));
            put16(out, static_cast<std::uint16_t>(attrs_.size() / 4));
            put16(out, static_cast<std::uint16_t>(funcs_.size() / 8));
            put16(out, static_cast<std::uint16_t>(mattrs_.size()));
            put16(out, static_cast<std::uint16_t>(fattrs_.size()));
            put16(out, static_cast<std::uint16_t>(aux_.size()));
            put16(out, top_at);
            put16(out, static_cast<std::uint16_t>(strings_.size()));
            put16(out, 0);
            const std::uint32_t version = s_.ir_version.value_or(0);
            put16(out, static_cast<std::uint16_t>(version & 0xFFFF));
            put16(out, static_cast<std::uint16_t>(version >> 16));
            const auto bytes = [&](const std::vector<std::uint8_t>& b) { out.insert(out.end(), b.begin(), b.end()); };
            bytes(nodes_);
            bytes(members_);
            bytes(attrs_);
            bytes(funcs_);
            for (const std::vector<sparse>* table : {&mattrs_, &fattrs_})
               for (const sparse& e : *table)
                  put16(out, e.index), put16(out, e.first), put16(out, e.count);
            for (std::uint16_t w : aux_)
               put16(out, w);
            bytes(strings_);
            return out;
         }

        private:
         struct sparse
         {
            std::uint16_t index, first, count;
         };
         struct pending_member
         {
            std::uint16_t name, type;
            range_t       attrs;
         };
         struct pending
         {
            kind                        k;
            std::uint8_t                flags  = 0;
            bool                        direct = false;  // `a` is the operand; otherwise `ax` goes to aux
            bool                        unique = false;  // never shared with an equal node
            std::uint16_t               a      = 0;
            std::vector<std::uint16_t>  ax{};
            std::vector<pending_member> members{};
            int                         member_slot = -1;  // the word of `ax` that takes first_member
         };

         std::uint16_t count(std::size_t n)
         {
            if (n >= none)
               ok_ = false;
            return static_cast<std::uint16_t>(n);
         }

         std::uint16_t str(std::string_view text)
         {
            std::string key{text};
            if (auto it = strings_ids_.find(key); it != strings_ids_.end())
               return it->second;
            const std::size_t at = strings_.size();
            if (at + text.size() + 5 >= none)
            {
               ok_ = false;
               return 0;
            }
            if (text.size() < 255)
               strings_.push_back(static_cast<std::uint8_t>(text.size()));
            else
            {
               strings_.push_back(255);
               const auto n = static_cast<std::uint32_t>(text.size());
               put16(strings_, static_cast<std::uint16_t>(n & 0xFFFF));
               put16(strings_, static_cast<std::uint16_t>(n >> 16));
            }
            strings_.insert(strings_.end(), text.begin(), text.end());
            strings_ids_.emplace(std::move(key), static_cast<std::uint16_t>(at));
            return static_cast<std::uint16_t>(at);
         }

         range_t attr_run(const std::vector<Attribute>& attributes)
         {
            if (attributes.empty())
               return {};
            std::string key;
            for (const Attribute& a : attributes)
            {
               put16(key, str(a.name));
               put16(key, a.value ? str(*a.value) : none);
            }
            const std::uint16_t n = count(attributes.size());
            if (auto it = attr_runs_.find(key); it != attr_runs_.end())
               return {it->second, n};
            const std::uint16_t first = count(attrs_.size() / 4);
            attrs_.insert(attrs_.end(), key.begin(), key.end());
            attr_runs_.emplace(std::move(key), first);
            return {first, n};
         }

         std::uint16_t record(const std::vector<std::uint16_t>& words)
         {
            const std::uint16_t at = count(aux_.size());
            aux_.insert(aux_.end(), words.begin(), words.end());
            return at;
         }

         std::vector<pending_member> lower_members(const std::vector<Member>& members)
         {
            std::vector<pending_member> out;
            out.reserve(members.size());
            for (const Member& m : members)
            {
               const std::uint16_t type = lower(*m.type);
               out.push_back({str(m.name), type, attr_run(m.attributes)});
            }
            return out;
         }
         std::uint16_t append_members(const std::vector<pending_member>& members)
         {
            const std::uint16_t first = count(members_.size() / 4);
            for (const pending_member& m : members)
            {
               if (m.attrs.count)
                  mattrs_.push_back({count(members_.size() / 4), m.attrs.first, m.attrs.count});
               put16(members_, m.name);
               put16(members_, m.type);
            }
            return first;
         }

         range_t lower_funcs(const std::vector<Func>& funcs)
         {
            struct entry
            {
               func_t  f;
               range_t attrs;
            };
            std::vector<entry> entries;
            entries.reserve(funcs.size());
            for (const Func& f : funcs)
            {
               const auto          params = lower_members(f.params);
               const std::uint16_t result = f.result ? lower(**f.result) : none;
               const std::uint16_t first  = append_members(params);
               entries.push_back({{str(f.name), first, count(params.size()), result}, attr_run(f.attributes)});
            }
            const std::uint16_t first = count(funcs_.size() / 8);
            for (const entry& e : entries)
            {
               if (e.attrs.count)
                  fattrs_.push_back({count(funcs_.size() / 8), e.attrs.first, e.attrs.count});
               put16(funcs_, e.f.name);
               put16(funcs_, e.f.first_param);
               put16(funcs_, e.f.param_count);
               put16(funcs_, e.f.result);
            }
            return {first, count(funcs.size())};
         }

         std::uint16_t emit(pending& p)
         {
            std::string key;
            if (!p.unique)
            {
               key.push_back(static_cast<char>(p.k));
               key.push_back(static_cast<char>(p.flags));
               if (p.direct)
                  put16(key, p.a);
               else
               {
                  for (std::uint16_t w : p.ax)
                     put16(key, w);
                  key.push_back('\x01');
                  for (const pending_member& m : p.members)
                     put16(key, m.name), put16(key, m.type), put16(key, m.attrs.first), put16(key, m.attrs.count);
               }
               if (auto it = node_ids_.find(key); it != node_ids_.end())
                  return it->second;
            }
            std::uint16_t a = p.a;
            if (!p.direct)
            {
               if (p.member_slot >= 0)
                  p.ax[static_cast<std::size_t>(p.member_slot)] = append_members(p.members);
               a = record(p.ax);
            }
            const std::uint16_t index = count(nodes_.size() / 4);
            nodes_.push_back(static_cast<std::uint8_t>(p.k));
            nodes_.push_back(p.flags);
            put16(nodes_, a);
            if (!p.unique)
               node_ids_.emplace(std::move(key), index);
            return index;
         }

         std::uint16_t lower(const AnyType& type)
         {
            return std::visit([&](const auto& alt) { return lower_alt(alt); }, type.value);
         }

         std::uint16_t lower_record(kind k, const std::vector<Member>& members,
                                    const std::vector<Attribute>& attributes)
         {
            pending p{};
            p.k = k;
            p.members     = lower_members(members);
            p.ax          = {count(members.size()), 0};
            p.member_slot = 1;
            if (const range_t at = attr_run(attributes); at.count)
            {
               p.flags = 1;
               p.ax.push_back(at.count);
               p.ax.push_back(at.first);
            }
            return emit(p);
         }
         std::uint16_t lower_unary(kind k, const AnyType& elem)
         {
            pending p{};
            p.k = k;
            p.direct = true;
            p.a = lower(elem);
            return emit(p);
         }
         std::uint16_t lower_sized(kind k, const AnyType& elem, std::uint64_t n)
         {
            pending p{};
            p.k = k;
            p.ax.push_back(lower(elem));
            p.flags = n <= 0xFFFF ? 0 : n <= 0xFFFFFFFFull ? 1 : 2;
            for (unsigned w = 0; w < (1u << p.flags); ++w)
               p.ax.push_back(static_cast<std::uint16_t>(n >> (16 * w)));
            return emit(p);
         }

         std::uint16_t lower_alt(const schema_types::Struct& v)
         {
            return lower_record(kind::struct_, v.members, v.attributes);
         }
         std::uint16_t lower_alt(const schema_types::Object& v)
         {
            return lower_record(kind::object, v.members, v.attributes);
         }
         std::uint16_t lower_alt(const schema_types::Variant& v)
         {
            return lower_record(kind::variant, v.members, v.attributes);
         }
         std::uint16_t lower_alt(const schema_types::List& v) { return lower_unary(kind::list, *v.type); }
         std::uint16_t lower_alt(const schema_types::Option& v) { return lower_unary(kind::option, *v.type); }
         std::uint16_t lower_alt(const schema_types::Nested& v) { return lower_unary(kind::nested, *v.type); }
         std::uint16_t lower_alt(const schema_types::Array& v) { return lower_sized(kind::array, *v.type, v.len); }
         std::uint16_t lower_alt(const schema_types::BoundedList& v)
         {
            return lower_sized(kind::bounded_list, *v.type, v.maxCount);
         }
         std::uint16_t lower_alt(const schema_types::Tuple& v)
         {
            pending p{};
            p.k = kind::tuple;
            p.ax.push_back(count(v.members.size()));
            for (const auto& m : v.members)
               p.ax.push_back(lower(*m));
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Int& v)
         {
            pending p{};
            p.k = kind::int_;
            p.flags = static_cast<std::uint8_t>(v.isSigned ? 1 : 0);
            if (v.bits <= 0xFFFF)
            {
               p.direct = true;
               p.a      = static_cast<std::uint16_t>(v.bits);
            }
            else
            {
               p.flags |= 2;
               p.ax = {static_cast<std::uint16_t>(v.bits & 0xFFFF), static_cast<std::uint16_t>(v.bits >> 16)};
            }
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Float& v)
         {
            pending p{};
            p.k = kind::float_;
            p.ax = {static_cast<std::uint16_t>(v.exp & 0xFFFF), static_cast<std::uint16_t>(v.exp >> 16),
                    static_cast<std::uint16_t>(v.mantissa & 0xFFFF), static_cast<std::uint16_t>(v.mantissa >> 16)};
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Custom& v)
         {
            pending p{};
            p.k = kind::custom;
            p.ax.push_back(lower(*v.type));
            p.ax.push_back(str(v.id));
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Resource& v)
         {
            pending p{};
            p.k      = kind::resource;
            p.unique = true;
            const range_t fn = lower_funcs(v.methods), at = attr_run(v.attributes);
            p.ax = {str(v.name), fn.count, fn.first, at.count, at.first};
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Type& v)
         {
            pending p{};
            p.k = kind::type;
            p.direct = true;
            if (auto it = named_.find(std::string_view{v.type}); it != named_.end())
               p.a = it->second;
            else
            {
               p.flags = 1;
               p.a     = str(v.type);
            }
            return emit(p);
         }
         std::uint16_t lower_alt(const schema_types::Enum& v)
         {
            pending p{};
            p.k = kind::enum_;
            for (const auto& e : v.members)
               if (e.value > 0xFFFF)
                  p.flags = 1;
            p.ax.push_back(lower(*v.type));
            p.ax.push_back(count(v.members.size()));
            for (const auto& e : v.members)
            {
               p.ax.push_back(str(e.name));
               for (unsigned w = 0; w < (p.flags ? 4u : 1u); ++w)
                  p.ax.push_back(static_cast<std::uint16_t>(e.value >> (16 * w)));
            }
            return emit(p);
         }

         const Schema&                                       s_;
         bool                                                ok_ = true;
         std::vector<std::uint8_t>                           nodes_, members_, attrs_, funcs_, strings_;
         std::vector<std::uint16_t>                          aux_;
         std::vector<sparse>                                 mattrs_, fattrs_;
         std::unordered_map<std::string, std::uint16_t>      strings_ids_, node_ids_, attr_runs_;
         std::unordered_map<std::string_view, std::uint16_t> named_;
      };

      class reader
      {
        public:
         explicit reader(const view& v) : v_(v) {}
         bool ok = true;

         std::vector<Attribute> attrs(range_t r) const
         {
            std::vector<Attribute> out;
            out.reserve(r.count);
            for (std::uint16_t i = 0; i < r.count; ++i)
            {
               const attr_t a = v_.attr(static_cast<std::uint16_t>(r.first + i));
               out.push_back({std::string{v_.str(a.name)},
                              a.value == none ? std::nullopt : std::optional<std::string>{v_.str(a.value)}});
            }
            return out;
         }
         std::vector<Member> members(range_t r, int depth)
         {
            std::vector<Member> out;
            out.reserve(r.count);
            for (std::uint16_t i = 0; i < r.count; ++i)
            {
               const auto     index = static_cast<std::uint16_t>(r.first + i);
               const member_t m     = v_.member(index);
               out.push_back({std::string{v_.str(m.name)}, schema_types::Box<AnyType>{type(m.type, depth)},
                              attrs(v_.member_attrs(index))});
            }
            return out;
         }
         std::vector<Func> funcs(range_t r, int depth)
         {
            std::vector<Func> out;
            out.reserve(r.count);
            for (std::uint16_t i = 0; i < r.count; ++i)
            {
               const auto   index = static_cast<std::uint16_t>(r.first + i);
               const func_t f     = v_.func(index);
               Func         fn;
               fn.name   = std::string{v_.str(f.name)};
               fn.params = members({f.first_param, f.param_count}, depth);
               if (f.result != none)
                  fn.result = schema_types::Box<AnyType>{type(f.result, depth)};
               fn.attributes = attrs(v_.func_attrs(index));
               out.push_back(std::move(fn));
            }
            return out;
         }
         std::uint64_t wide(std::size_t at, unsigned words) const
         {
            std::uint64_t out = 0;
            for (unsigned w = 0; w < words; ++w)
               out |= static_cast<std::uint64_t>(v_.aux(at + w)) << (16 * w);
            return out;
         }
         AnyType type(std::uint16_t index, int depth)
         {
            if (depth >= max_depth)
            {
               ok = false;
               return {};
            }
            const node_t        n = v_.node(index);
            const std::uint16_t a = n.a;
            const int           d = depth + 1;
            switch (n.k)
            {
               case kind::struct_:
               case kind::object:
               case kind::variant:
               {
                  auto ms = members({v_.aux(a + 1u), v_.aux(a)}, d);
                  auto at = n.flags ? attrs({v_.aux(a + 3u), v_.aux(a + 2u)}) : std::vector<Attribute>{};
                  if (n.k == kind::struct_)
                     return schema_types::Struct{std::move(ms), std::move(at)};
                  if (n.k == kind::object)
                     return schema_types::Object{std::move(ms), std::move(at)};
                  return schema_types::Variant{std::move(ms), std::move(at)};
               }
               case kind::list:
                  return schema_types::List{type(a, d)};
               case kind::option:
                  return schema_types::Option{type(a, d)};
               case kind::nested:
                  return schema_types::Nested{type(a, d)};
               case kind::array:
                  return schema_types::Array{type(v_.aux(a), d), wide(a + 1u, 1u << n.flags)};
               case kind::bounded_list:
                  return schema_types::BoundedList{type(v_.aux(a), d), wide(a + 1u, 1u << n.flags)};
               case kind::tuple:
               {
                  schema_types::Tuple t;
                  for (std::uint16_t e = 0; e < v_.aux(a); ++e)
                     t.members.emplace_back(type(v_.aux(a + 1u + e), d));
                  return t;
               }
               case kind::int_:
                  return schema_types::Int{(n.flags & 2) ? static_cast<std::uint32_t>(wide(a, 2)) : a, (n.flags & 1) != 0};
               case kind::float_:
                  return schema_types::Float{static_cast<std::uint32_t>(wide(a, 2)), static_cast<std::uint32_t>(wide(a + 2u, 2))};
               case kind::custom:
                  return schema_types::Custom{type(v_.aux(a), d), std::string{v_.str(v_.aux(a + 1u))}};
               case kind::resource:
                  return schema_types::Resource{std::string{v_.str(v_.aux(a))}, funcs({v_.aux(a + 2u), v_.aux(a + 1u)}, d),
                                  attrs({v_.aux(a + 4u), v_.aux(a + 3u)})};
               case kind::type:
                  return schema_types::Type{std::string{v_.str((n.flags & 1) ? a : v_.member(a).name)}};
               case kind::enum_:
               {
                  schema_types::Enum              e{type(v_.aux(a), d), {}};
                  const std::size_t per = n.flags ? 5 : 2;
                  for (std::size_t i = 0; i < v_.aux(a + 1u); ++i)
                     e.members.push_back({std::string{v_.str(v_.aux(a + 2 + i * per))},
                                          wide(a + 3 + i * per, n.flags ? 4 : 1)});
                  return e;
               }
            }
            ok = false;
            return {};
         }

        private:
         const view& v_;
      };
   }  // namespace detail

   // Schema → flat bytes. nullopt: the schema exceeds the 16-bit limits.
   inline std::optional<std::vector<char>> encode(const Schema& schema)
   {
      return detail::builder{schema}.run();
   }

   // Flat view → Schema, equal to the one that was encoded.
   inline std::optional<Schema> to_schema(const view& v)
   {
      detail::reader r{v};
      Schema         s;
      s.ir_version = v.ir_version();
      for (std::uint16_t i = 0; i < v.named_count(); ++i)
      {
         const member_t m = v.member(i);
         s.types.push_back({std::string{v.str(m.name)}, schema_types::Box<AnyType>{r.type(m.type, 0)},
                            r.attrs(v.member_attrs(i))});
      }
      const auto strings = [&](std::size_t at, std::size_t count) {
         std::vector<std::string> out;
         for (std::size_t i = 0; i < count; ++i)
            out.emplace_back(v.str(v.aux(at + i)));
         return out;
      };
      std::size_t t        = v.top();
      s.package.name       = std::string{v.str(v.aux(t))};
      s.package.version    = std::string{v.str(v.aux(t + 1))};
      s.package.attributes = r.attrs({v.aux(t + 3), v.aux(t + 2)});
      const std::size_t n_ifaces = v.aux(t + 4);
      t += 5;
      for (std::size_t i = 0; i < n_ifaces; ++i)
      {
         const std::size_t at = v.aux(t + i);
         Interface         in;
         in.name       = std::string{v.str(v.aux(at))};
         in.attributes = r.attrs({v.aux(at + 2), v.aux(at + 1)});
         in.funcs      = r.funcs({v.aux(at + 4), v.aux(at + 3)}, 0);
         in.type_names = strings(at + 6, v.aux(at + 5));
         s.interfaces.push_back(std::move(in));
      }
      t += n_ifaces;
      const std::size_t n_worlds = v.aux(t);
      t += 1;
      for (std::size_t i = 0; i < n_worlds; ++i)
      {
         const std::size_t at = v.aux(t + i);
         World             w;
         w.name       = std::string{v.str(v.aux(at))};
         w.attributes = r.attrs({v.aux(at + 2), v.aux(at + 1)});
         const std::size_t imports = v.aux(at + 3);
         for (std::size_t k = 0; k < imports; ++k)
            w.imports.push_back(
               {std::string{v.str(v.aux(at + 4 + 2 * k))}, std::string{v.str(v.aux(at + 5 + 2 * k))}});
         w.exports = strings(at + 5 + 2 * imports, v.aux(at + 4 + 2 * imports));
         s.worlds.push_back(std::move(w));
      }
      t += n_worlds;
      const std::size_t n_uses = v.aux(t);
      t += 1;
      for (std::size_t i = 0; i < n_uses; ++i)
      {
         const std::size_t at = v.aux(t + i);
         Use               u;
         u.package        = std::string{v.str(v.aux(at))};
         u.interface_name = std::string{v.str(v.aux(at + 1))};
         u.version        = std::string{v.str(v.aux(at + 2))};
         for (std::size_t k = 0; k < v.aux(at + 3); ++k)
         {
            const std::uint16_t alias = v.aux(at + 5 + 2 * k);
            u.items.push_back({std::string{v.str(v.aux(at + 4 + 2 * k))},
                               alias == none ? std::nullopt : std::optional<std::string>{v.str(alias)}});
         }
         s.uses.push_back(std::move(u));
      }
      if (!r.ok)
         return std::nullopt;
      return s;
   }
}  // namespace psio::schema_flat
