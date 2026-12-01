// pql_rtokens — can a binary GraphQL query (pql) with a PSSZ response carry
// the queries psibase's tokens query service ("r-tokens") really gets?
//
// EXPERIMENT, not library code. It models the r-tokens GraphQL schema in C++
// (the service itself is Rust on async-graphql), takes the query texts the
// psibase front ends and plugins send it, and for each one checks:
//
//   1. query    GraphQL text -> plan -> pql bytes -> GraphQL text -> plan.
//               The response of the re-derived query equals the original's,
//               and re-encoding gives the same pql bytes. So pql (plus the
//               response keys the client keeps) loses nothing.
//   2. response the JSON `data` -> PSSZ of a type derived from (schema IR x
//               query) -> JSON, through the existing schema-driven codec
//               (pssz_ir_json.hpp). The text comes back byte-identical.
//   3. sizes    of all four.
//
// What it does NOT do: execute from the pql units, or write the PSSZ response
// directly. The existing text executor runs the plan, and the response PSSZ is
// produced from its JSON. So this tests whether the two formats can express
// these shapes, not how fast a native server would be.
//
// pql as tested here (little-endian u16 units):
//   header 8 bytes: 'p' version op 0, unit count:u16, heap bytes:u16
//   field unit      field:12 | SET 0x1000 | ARGS 0x2000
//     if SET        +1 unit: the units of the selection set below
//     if ARGS       +1 unit per argument: last:1 param:5 src:2 small:8
//                   src 0: the value is `small` (an integer 0..255, a bool)
//                   src 1: +1 unit, the heap offset of the typed value
//                   src 2: null
//   heap            Int: 4 bytes; AccountNumber: 8; String: u16 length, bytes;
//                   list: u16 count, elements
// Aliases, variables, fragments and @skip/@include are resolved by the client
// before encoding; the client keeps the response keys.

#include <psio/graphql.hpp>
#include <psio/name.hpp>
#include <psio/pssz.hpp>
#include <psio/pssz_ir.hpp>
#include <psio/pssz_ir_custom.hpp>
#include <psio/pssz_ir_json.hpp>
#include <psio/schema_builder.hpp>
#include <psio/schema_flat.hpp>

#include "pql_native.hpp"
#include <psio/schema_ir.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ── The r-tokens schema, as C++ ─────────────────────────────────────────────
// Field names and nullability follow packages/user/Tokens (tables.rs,
// query-service/src/lib.rs, events.rs). Fields the Rust computes
// (#[ComplexObject]) are plain members here: only the shape matters.
namespace rt
{
   namespace gql = psio::graphql;

   // A number on the wire, a name in JSON and GraphQL.
   struct AccountNumber
   {
      std::uint64_t value = 0;
   };
   PSIO_REFLECT(AccountNumber, definitionWillNotChange(), value)
   struct AccountNumberText
   {
      static constexpr std::string_view schema_id = "AccountNumber";
      static std::size_t packsize(const AccountNumber& a) { return psio::number_to_name(a.value).size(); }
      static void        encode(const AccountNumber& a, std::string& s) { s += psio::number_to_name(a.value); }
      static psio::codec_status validate(std::span<const char> t) noexcept
      {
         return !t.empty() && psio::name_to_number(std::string_view{t.data(), t.size()}) != 0
                   ? psio::codec_ok()
                   : psio::codec_fail("not an account name", 0, "AccountNumber");
      }
      static psio::codec_status validate_strict(std::span<const char> t) noexcept { return validate(t); }
      static AccountNumber      decode(std::span<const char> t)
      {
         return {psio::name_to_number(std::string_view{t.data(), t.size()})};
      }
   };
}  // namespace rt
PSIO_ADAPTER(rt::AccountNumber, psio::text_category, rt::AccountNumberText)

namespace rt
{
   inline AccountNumber acct(std::string_view name) { return {psio::name_to_number(name)}; }

   struct TokenFlagsJson
   {
      bool untransferable = false, unrecallable = false;
   };
   PSIO_REFLECT(TokenFlagsJson, untransferable, unrecallable)
   struct BalanceFlagsJson
   {
      bool autoDebit = false, keepZeroBalances = false;
   };
   PSIO_REFLECT(BalanceFlagsJson, autoDebit, keepZeroBalances)

   struct Token
   {
      std::uint32_t                id = 0;
      std::uint32_t                nftId = 0;
      std::uint8_t                 precision = 0;
      std::optional<AccountNumber> owner;
      std::string                  currentSupply, issuedSupply, maxIssuedSupply, burnedSupply;  // Decimal
      TokenFlagsJson               settings;
      std::optional<AccountNumber> symbol;
      std::optional<std::string>   iconHash;
   };
   PSIO_REFLECT(Token, id, nftId, precision, owner, currentSupply, issuedSupply, maxIssuedSupply, burnedSupply,
                settings, symbol, iconHash)

   struct Balance
   {
      AccountNumber                account;
      std::uint32_t                tokenId = 0;
      std::string                  balance;  // Decimal
      BalanceFlagsJson             settings;
      std::optional<AccountNumber> symbol;
      std::optional<std::string>   iconHash;
      std::uint8_t                 precision = 0;
   };
   PSIO_REFLECT(Balance, account, tokenId, balance, settings, symbol, iconHash, precision)

   struct SharedBalance
   {
      AccountNumber                creditor, debitor;
      std::uint32_t                tokenId = 0;
      Token                        token;
      std::string                  balance;
      std::optional<AccountNumber> symbol;
      std::optional<std::string>   iconHash;
      std::uint8_t                 precision = 0;
   };
   PSIO_REFLECT(SharedBalance, creditor, debitor, tokenId, token, balance, symbol, iconHash, precision)

   struct UserPendingRecord
   {
      std::uint64_t sharedBalId = 0;
      SharedBalance sharedBal;
   };
   PSIO_REFLECT(UserPendingRecord, sharedBalId, sharedBal)

   struct UserConfig
   {
      AccountNumber    account;
      std::uint8_t     flags = 0;
      BalanceFlagsJson settings;
   };
   PSIO_REFLECT(UserConfig, account, flags, settings)

   struct Block
   {
      std::uint32_t blockNum = 0;
      std::string   blockTime;
   };
   PSIO_REFLECT(Block, blockNum, blockTime)
   struct BalanceEvent
   {
      std::optional<Block> block;
      std::uint32_t        tokenId = 0;
      AccountNumber        account, counterParty;
      std::string          action, amount, memo;
   };
   PSIO_REFLECT(BalanceEvent, block, tokenId, account, counterParty, action, amount, memo)

   // The Relay connection shape psibase exposes: edges { node cursor },
   // the `nodes` shortcut, pageInfo.
   struct PageInfo
   {
      bool                       hasPreviousPage = false, hasNextPage = false;
      std::optional<std::string> startCursor, endCursor;
   };
   PSIO_REFLECT(PageInfo, hasPreviousPage, hasNextPage, startCursor, endCursor)

#define RT_CONNECTION(NODE)                                                                              \
   struct NODE##Edge                                                                                     \
   {                                                                                                     \
      std::reference_wrapper<const NODE> node;                                                           \
      std::string                        cursor;                                                         \
   };                                                                                                    \
   PSIO_REFLECT(NODE##Edge, node, cursor)                                                                \
   /* One page: references to the rows; edges are built only when selected. */                           \
   struct NODE##Connection                                                                               \
   {                                                                                                     \
      std::vector<std::reference_wrapper<const NODE>> rows;                                              \
      std::size_t                                     base = 0;                                          \
      PageInfo                                        pageInfo;                                          \
      std::vector<NODE##Edge> edges() const                                                              \
      {                                                                                                  \
         std::vector<NODE##Edge> out;                                                                    \
         out.reserve(rows.size());                                                                       \
         for (std::size_t i = 0; i < rows.size(); ++i)                                                   \
            out.push_back({rows[i], std::to_string(base + i)});                                          \
         return out;                                                                                     \
      }                                                                                                  \
      const std::vector<std::reference_wrapper<const NODE>>& nodes() const { return rows; }             \
   };                                                                                                    \
   PSIO_REFLECT(NODE##Connection, attr(rows, psio::graphql::hidden), attr(base, psio::graphql::hidden),  \
                pageInfo, method(edges), method(nodes))                                                  \
   inline NODE##Connection page_of(const std::vector<std::reference_wrapper<const NODE>>& all,           \
                                   std::optional<std::int32_t> first, std::optional<std::int32_t> last,  \
                                   const std::optional<std::string>& after)                              \
   {                                                                                                     \
      std::size_t begin = after ? std::min<std::size_t>(std::strtoul(after->c_str(), nullptr, 10) + 1, all.size()) : 0,         \
                  end   = all.size();                                                                    \
      if (first && *first >= 0 && begin + static_cast<std::size_t>(*first) < end)                        \
         end = begin + static_cast<std::size_t>(*first);                                                 \
      if (last && *last >= 0 && end - begin > static_cast<std::size_t>(*last))                           \
         begin = end - static_cast<std::size_t>(*last);                                                  \
      NODE##Connection c;                                                                                \
      c.rows.assign(all.begin() + static_cast<std::ptrdiff_t>(begin),                                    \
                    all.begin() + static_cast<std::ptrdiff_t>(end));                                     \
      c.base                     = begin;                                                                \
      c.pageInfo.hasPreviousPage = begin > 0;                                                            \
      c.pageInfo.hasNextPage     = end < all.size();                                                     \
      if (begin < end)                                                                                   \
      {                                                                                                  \
         c.pageInfo.startCursor = std::to_string(begin);                                                 \
         c.pageInfo.endCursor   = std::to_string(end - 1);                                               \
      }                                                                                                  \
      return c;                                                                                          \
   }
   RT_CONNECTION(Balance)
   RT_CONNECTION(UserPendingRecord)
   RT_CONNECTION(BalanceEvent)

   struct Db
   {
      std::vector<Token>             tokens;
      std::vector<Balance>           balances;
      std::vector<UserPendingRecord> pending;
      std::vector<BalanceEvent>      events;
   };

   // `scale` multiplies the rows: 1 for the checks, more for the benchmark.
   inline Db make_db(std::uint32_t scale = 1)
   {
      Db db;
      db.tokens = {
         {1, 11, 4, acct("symbol"), "1000000.0000", "1000000.0000", "21000000.0000", "0.0000", {false, false},
          acct("psi"), std::nullopt},
         {2, 12, 8, acct("alice"), "250.00000000", "300.00000000", "1000.00000000", "50.00000000", {true, false},
          acct("btc"), std::string{"5f2a9c0e7b1d4a63"}},
         {3, 13, 2, std::nullopt, "42.00", "42.00", "100.00", "0.00", {false, true}, std::nullopt, std::nullopt},
      };
      for (std::uint32_t i = 0; i < 3 * scale; ++i)
      {
         const Token& t = db.tokens[i % 3];
         db.balances.push_back({acct("alice"), t.id + 3 * (i / 3), std::to_string(1523 + 7 * i) + ".2500",
                                {i % 2 == 0, i % 3 == 2}, t.symbol, t.iconHash, t.precision});
      }
      for (std::uint32_t i = 0; i < 2 * scale; ++i)
      {
         const Token& t = db.tokens[i % 2];
         db.pending.push_back({901 + i, {acct(i % 2 ? "carol" : "bob"), acct("alice"), t.id, t,
                                         std::to_string(12 + i) + ".5000", t.symbol, t.iconHash, t.precision}});
      }
      const char* actions[] = {"credited", "debited", "uncredited", "credited", "debited"};
      for (std::uint32_t i = 0; i < 5 * scale; ++i)
         db.events.push_back(
            {i % 2 ? std::optional<Block>{Block{1000 + i, "2026-11-30T12:00:0" + std::to_string(i % 10) + "Z"}}
                   : std::nullopt,
             1, acct("alice"), acct(i % 2 ? "bob" : "carol"), actions[i % 5], std::to_string(10 + i) + ".0000",
             i % 5 == 2 ? "refund for order 7" : ""});
      return db;
   }

   struct Query
   {
      const Db*                    db = nullptr;
      std::optional<AccountNumber> auth;

      bool allowed(AccountNumber user) const { return auth && auth->value == user.value; }

      std::optional<Token> token(std::string tokenId) const
      {
         for (const Token& t : db->tokens)
            if (std::to_string(t.id) == tokenId)
               return t;
         return std::nullopt;
      }
      UserConfig userSettings(AccountNumber user) const { return {user, 1, {true, false}}; }
      gql::result<BalanceConnection> userBalances(AccountNumber user, std::optional<std::int32_t> first,
                                                  std::optional<std::int32_t> last, std::optional<std::string> before,
                                                  std::optional<std::string> after) const
      {
         (void)before;
         if (!allowed(user))
            return gql::fail("permission denied: the user must authorize your app to make this query.");
         return page_of(std::vector<std::reference_wrapper<const Balance>>{db->balances.begin(), db->balances.end()}, first,
                         last, after);
      }
      gql::result<UserPendingRecordConnection> userPending(AccountNumber user, std::optional<std::uint32_t> tokenId,
                                                           std::optional<std::int32_t> first,
                                                           std::optional<std::int32_t> last,
                                                           std::optional<std::string>  before,
                                                           std::optional<std::string>  after) const
      {
         (void)before;
         if (!allowed(user))
            return gql::fail("permission denied: the user must authorize your app to make this query.");
         std::vector<std::reference_wrapper<const UserPendingRecord>> rows;
         for (const auto& r : db->pending)
            if (!tokenId || r.sharedBal.tokenId == *tokenId)
               rows.push_back(r);
         return page_of(rows, first, last, after);
      }
      gql::result<BalanceEventConnection> balChanges(std::uint32_t tokenId, AccountNumber account,
                                                     std::optional<std::vector<std::string>> counterParties,
                                                     std::optional<std::vector<std::string>> excludedCounterParties,
                                                     std::optional<std::string> action, std::optional<std::string> amountMin,
                                                     std::optional<std::string> amountMax, std::optional<std::string> memo,
                                                     std::optional<std::int32_t> first, std::optional<std::int32_t> last,
                                                     std::optional<std::string> before,
                                                     std::optional<std::string> after) const
      {
         (void)excludedCounterParties, (void)amountMin, (void)amountMax, (void)memo, (void)before;
         if (!allowed(account))
            return gql::fail("permission denied: the user must authorize your app to make this query.");
         std::vector<std::reference_wrapper<const BalanceEvent>> rows;
         for (const auto& e : db->events)
         {
            if (e.tokenId != tokenId || (action && e.action != *action))
               continue;
            bool keep = !counterParties || counterParties->empty();
            if (counterParties)
               for (const auto& cp : *counterParties)
                  keep = keep || psio::number_to_name(e.counterParty.value).find(cp) != std::string::npos;
            if (keep)
               rows.push_back(e);
         }
         return page_of(rows, first, last, after);
      }
   };
   PSIO_REFLECT(Query, attr(db, psio::graphql::hidden), attr(auth, psio::graphql::hidden), method(token, tokenId),
                method(userSettings, user), method(userBalances, user, first, last, before, after),
                method(userPending, user, tokenId, first, last, before, after),
                method(balChanges, tokenId, account, counterParties, excludedCounterParties, action, amountMin,
                       amountMax, memo, first, last, before, after))
}  // namespace rt

namespace
{
   namespace gq  = psio::graphql;
   namespace st  = psio::schema_types;
   using api     = gq::schema<rt::Query>;
   using bytes_t = std::vector<std::uint8_t>;

   constexpr std::uint16_t SET = 0x1000, ARGS = 0x2000;

   // ── pql ──────────────────────────────────────────────────────────────
   struct pql
   {
      std::vector<std::uint16_t> units;
      bytes_t                    heap;
      std::vector<std::string>   keys;  // response keys, kept by the client
      std::string                why;   // set when something is not expressible

      std::vector<char> bytes() const
      {
         std::vector<char> out{'p', 1, 0, 0};
         const auto        put = [&](std::uint16_t v) { out.push_back(char(v & 0xFF)), out.push_back(char(v >> 8)); };
         put(static_cast<std::uint16_t>(units.size()));
         put(static_cast<std::uint16_t>(heap.size()));
         for (std::uint16_t u : units)
            put(u);
         out.insert(out.end(), heap.begin(), heap.end());
         return out;
      }
   };

   bool is_account(gq::type_ref t) { return t.named->name == "AccountNumber"; }
   bool is_wide_int(gq::type_ref t) { return t.named->name == "Int64" || t.named->name == "UInt64"; }

   bool encode_value(const gq::document& d, std::uint32_t id, gq::type_ref t, unsigned level, pql& out)
   {
      const gq::in_node& n   = d.values.nodes[id];
      const auto         raw = [&](const void* p, std::size_t size) {
         out.heap.insert(out.heap.end(), static_cast<const std::uint8_t*>(p),
                         static_cast<const std::uint8_t*>(p) + size);
      };
      if (level < t.depth)
      {
         std::uint16_t count = 0;
         if (n.kind != gq::value_kind::list)
         {
            count = 1;
            raw(&count, 2);
            return encode_value(d, id, t, level + 1, out);
         }
         for (std::uint32_t c = n.child; c != gq::nil; c = d.values.nodes[c].next)
            ++count;
         raw(&count, 2);
         for (std::uint32_t c = n.child; c != gq::nil; c = d.values.nodes[c].next)
            if (!encode_value(d, c, t, level + 1, out))
               return false;
         return true;
      }
      const std::string_view text = d.values.text_of(n);
      switch (n.kind)
      {
         case gq::value_kind::integer:
         {
            const std::int64_t v = std::stoll(std::string{text});
            raw(&v, is_wide_int(t) ? 8 : 4);
            return true;
         }
         case gq::value_kind::boolean:
            out.heap.push_back(n.flag);
            return true;
         case gq::value_kind::string:
         case gq::value_kind::enumeration:
         {
            if (is_account(t))
            {
               const std::uint64_t v = psio::name_to_number(text);
               raw(&v, 8);
               return true;
            }
            const auto len = static_cast<std::uint16_t>(text.size());
            raw(&len, 2);
            raw(text.data(), text.size());
            return true;
         }
         default:
            out.why = "argument value kind not handled";
            return false;
      }
   }

   bool encode_set(const gq::document& d, std::uint32_t set, pql& out)
   {
      const gq::plan_set s = d.sets[set];
      for (std::uint32_t i = s.first; i < s.first + s.count; ++i)
      {
         const gq::plan_field& f = d.fields[i];
         if (f.meta != gq::meta_field::none || f.guard_count != 0 || f.group != 0 || f.slot >= 0x1000 ||
             f.desc->arg_count > 32)
         {
            out.why = "introspection, a per-request guard or a limit";
            return false;
         }
         std::vector<std::uint16_t> given;
         if (f.args != gq::nil)
            for (std::uint16_t a = 0; a < f.desc->arg_count; ++a)
            {
               const std::uint32_t id = d.args[f.args + a];
               if (id != gq::nil && d.values.nodes[id].kind != gq::value_kind::absent)
                  given.push_back(a);
            }
         out.units.push_back(static_cast<std::uint16_t>(f.slot | (f.child != gq::nil ? SET : 0) |
                                                         (given.empty() ? 0 : ARGS)));
         out.keys.emplace_back(d.key_of(f));
         std::size_t length_at = 0;
         if (f.child != gq::nil)
         {
            length_at = out.units.size();
            out.units.push_back(0);
         }
         for (std::size_t g = 0; g < given.size(); ++g)
         {
            const std::uint16_t a    = given[g];
            const gq::type_ref  t    = f.desc->args[a].type;
            const std::uint32_t id   = d.args[f.args + a];
            const gq::in_node&  n    = d.values.nodes[id];
            const auto          head = static_cast<std::uint16_t>((g + 1 == given.size() ? 0x8000 : 0) | (a << 10));
            if (n.kind == gq::value_kind::variable)
            {
               out.why = "a variable (the client substitutes these before encoding)";
               return false;
            }
            if (n.kind == gq::value_kind::null)
               out.units.push_back(head | (2 << 8));
            else if (t.depth == 0 && n.kind == gq::value_kind::boolean)
               out.units.push_back(head | (n.flag ? 1 : 0));
            else if (t.depth == 0 && n.kind == gq::value_kind::integer && d.values.text_of(n).size() <= 3 &&
                     d.values.text_of(n)[0] != '-' && std::stoi(std::string{d.values.text_of(n)}) <= 255)
               out.units.push_back(static_cast<std::uint16_t>(head | std::stoi(std::string{d.values.text_of(n)})));
            else
            {
               out.units.push_back(head | (1 << 8));
               out.units.push_back(static_cast<std::uint16_t>(out.heap.size()));
               if (!encode_value(d, id, t, 0, out))
                  return false;
            }
         }
         if (f.child != gq::nil)
         {
            const std::size_t start = out.units.size();
            if (!encode_set(d, f.child, out))
               return false;
            out.units[length_at] = static_cast<std::uint16_t>(out.units.size() - start);
         }
      }
      return true;
   }

   pql encode(const gq::document& d)
   {
      pql out;
      if (d.operations.size() != 1 || d.operations[0].vars_count != 0)
         out.why = "one operation without variables is expected";
      else
         encode_set(d, d.operations[0].root, out);
      return out;
   }

   // pql -> GraphQL text, from the schema descriptors and the client's keys.
   struct decoder
   {
      const pql&  q;
      std::size_t key = 0;
      std::string text;

      void value(std::size_t& at, gq::type_ref t, unsigned level)
      {
         const auto rd = [&](void* p, std::size_t size) {
            std::memcpy(p, q.heap.data() + at, size);
            at += size;
         };
         if (level < t.depth)
         {
            std::uint16_t count = 0;
            rd(&count, 2);
            text += '[';
            for (std::uint16_t i = 0; i < count; ++i)
            {
               if (i)
                  text += ',';
               value(at, t, level + 1);
            }
            text += ']';
            return;
         }
         const std::string_view name = t.named->name;
         if (is_account(t))
         {
            std::uint64_t v = 0;
            rd(&v, 8);
            text += '"' + psio::number_to_name(v) + '"';
         }
         else if (name == "Int" || is_wide_int(t))
         {
            std::int64_t v = 0;
            if (is_wide_int(t))
               rd(&v, 8);
            else
            {
               std::int32_t narrow = 0;
               rd(&narrow, 4);
               v = narrow;
            }
            text += std::to_string(v);
         }
         else if (name == "Boolean")
            text += q.heap[at++] ? "true" : "false";
         else
         {
            std::uint16_t len = 0;
            rd(&len, 2);
            text += '"';
            for (std::uint16_t i = 0; i < len; ++i)
            {
               const char c = static_cast<char>(q.heap[at++]);
               if (c == '"' || c == '\\')
                  text += '\\';
               text += c;
            }
            text += '"';
         }
      }

      void set(const gq::type_desc* parent, std::size_t at, std::size_t end)
      {
         text += '{';
         bool first = true;
         while (at < end)
         {
            const std::uint16_t   u = q.units[at++];
            const gq::field_desc* f = nullptr;
            for (std::uint16_t i = 0; i < parent->field_count; ++i)
               if (parent->fields[i].slot == (u & 0x0FFF))
                  f = &parent->fields[i];
            if (!first)
               text += ' ';
            first = false;
            const std::string& k = q.keys[key++];
            if (k != f->name)
               text += k + ':';
            text += f->name;
            const std::size_t length = (u & SET) ? q.units[at++] : 0;
            if (u & ARGS)
            {
               text += '(';
               for (bool last = false; !last;)
               {
                  const std::uint16_t a     = q.units[at++];
                  const unsigned      param = (a >> 10) & 31, src = (a >> 8) & 3, small = a & 255;
                  const gq::arg_desc& arg   = f->args[param];
                  last                      = a & 0x8000;
                  text += std::string{arg.name} + ':';
                  if (src == 2)
                     text += "null";
                  else if (src == 0)
                     text += arg.type.named->name == "Boolean" ? (small ? "true" : "false") : std::to_string(small);
                  else
                  {
                     std::size_t heap_at = q.units[at++];
                     value(heap_at, arg.type, 0);
                  }
                  if (!last)
                     text += ',';
               }
               text += ')';
            }
            if (u & SET)
            {
               set(f->type.named, at, at + length);
               at += length;
            }
         }
         text += '}';
      }
   };

   std::string decode(const pql& q)
   {
      decoder d{q};
      d.set(api::desc.query, 0, q.units.size());
      return d.text;
   }

   std::string minify(std::string_view text)
   {
      const auto  word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '"'; };
      std::string out;
      bool        gap = false, quoted = false;
      for (char c : text)
      {
         if (c == '"')
            quoted = !quoted;
         if (!quoted && (std::isspace(static_cast<unsigned char>(c)) || c == ','))
         {
            gap = true;
            continue;
         }
         if (gap && !out.empty() && word(out.back()) && word(c))
            out += ' ';
         gap = false;
         out += c;
      }
      if (out.rfind("query", 0) == 0)
         out.erase(0, 5);
      return out;
   }

   // A field error names a line and column of the query text; pql has no
   // source positions (the client, which has the text and the path, adds
   // them), so they are left out of comparisons.
   std::string without_locations(std::string r)
   {
      for (std::size_t at; (at = r.find("\"locations\":[")) != std::string::npos;)
         r.erase(at, r.find(']', at) + 2 - at);
      return r;
   }
   std::size_t count_of(std::string_view text, std::string_view what)
   {
      std::size_t n = 0;
      for (std::size_t at = 0; (at = text.find(what, at)) != std::string_view::npos; at += what.size())
         ++n;
      return n;
   }

   struct query_case
   {
      std::string name, source, text;
   };

   struct outcome
   {
      bool        ok = false;
      std::string why;
      std::size_t gql = 0, pql = 0, json = 0, pssz = 0, errors = 0;
   };

   const psio::pssz_ir::CustomHandlers& handlers()
   {
      static const psio::pssz_ir::CustomHandlers h = [] {
         psio::pssz_ir::CustomHandlers out;
         out.add<rt::AccountNumber>();
         return out;
      }();
      return h;
   }

   // One query through both engines:
   //   text engine:  text -> plan -> JSON
   //   pql engine:   text -> plan -> pql bytes -> native executor -> PSSZ
   //                 -> (response type derived from the pql) -> JSON
   // and the JSON `data` must be the same text. Also: the native bytes are
   // the canonical PSSZ of the value (the schema-driven encoder, given the
   // JSON, writes the same bytes), and pql -> text -> pql is stable.
   outcome check(const rt::Query& root, const std::string& text)
   {
      outcome                o;
      gq::document           plan;
      std::vector<gq::error> errors;
      if (!api::compile(text, plan, errors))
         return o.why = "does not compile: " + (errors.empty() ? std::string{"?"} : std::string{errors[0].message}), o;
      std::string response;
      api::execute(plan, root, response);

      const pql q = encode(plan);
      if (!q.why.empty())
         return o.why = "not expressible: " + q.why, o;
      const std::vector<char> bytes = q.bytes();

      // pql -> text -> the same response and the same pql
      const std::string      back = decode(q);
      gq::document           plan2;
      std::vector<gq::error> errors2;
      std::string            response2;
      if (!api::compile(back, plan2, errors2))
         return o.why = "the decoded query does not compile: " + back, o;
      api::execute(plan2, root, response2);
      if (without_locations(response2) != without_locations(response))
         return o.why = "the decoded query answers differently: " + back, o;
      if (encode(plan2).bytes() != bytes)
         return o.why = "pql -> text -> pql is not stable", o;

      // native execution
      pqln::context     ctx;
      std::vector<char> wire;
      if (!pqln::execute(ctx, bytes, root, wire))
         return o.why = std::string{"native executor rejects it: "} + ctx.invalid, o;

      const std::string errors_mark = ",\"errors\":[";
      const std::size_t errors_at   = response.rfind(errors_mark);
      const bool        has_errors  = errors_at != std::string::npos;
      const std::string data        = response.substr(8, (has_errors ? errors_at : response.size() - 1) - 8);
      o.errors                      = has_errors ? count_of(response.substr(errors_at), "\"message\":") : 0;
      if (ctx.errors.size() != o.errors)
         return o.why = "field error count differs", o;

      psio::SchemaBuilder builder;
      const psio::AnyType type   = pqln::derive_response<rt::Query>(ctx, q.keys, builder);
      const psio::Schema  schema = std::move(builder).build();
      std::string         json;
      if (const auto st = psio::pssz_ir::pssz_to_json(schema, type, psio::ijson{}, std::span<const char>{wire}, json,
                                                      nullptr, &handlers());
          !st.ok())
         return o.why = "the response does not decode: " + std::string{st.error().what}, o;
      if (json != data)
         return o.why = "data differs\n    want: " + data + "\n    got:  " + json, o;
      std::vector<char> canonical;
      if (!psio::pssz_ir::json_to_pssz(schema, type, psio::ijson{}, std::span<const char>{data}, canonical, nullptr,
                                       psio::json_parser::automatic, &handlers())
              .ok() ||
          canonical != wire)
         return o.why = "the native bytes are not the canonical encoding", o;

      o.ok   = true;
      o.gql  = minify(text).size();
      o.pql  = bytes.size();
      o.json = data.size();
      o.pssz = wire.size();
      return o;
   }

   // ── Random queries over the schema ───────────────────────────────────
   std::string random_set(const gq::type_desc* type, std::mt19937& rng, int& alias)
   {
      std::vector<std::uint16_t> order(type->field_count);
      for (std::uint16_t i = 0; i < type->field_count; ++i)
         order[i] = i;
      std::shuffle(order.begin(), order.end(), rng);
      const std::size_t take = 1 + rng() % order.size();
      std::string       out  = "{";
      for (std::size_t i = 0; i < take; ++i)
      {
         const gq::field_desc& f = type->fields[order[i]];
         if (rng() % 4 == 0)
            out += "a" + std::to_string(alias++) + ":";
         out += std::string{f.name};
         if (f.type.named->kind == gq::type_kind::object)
            out += random_set(f.type.named, rng, alias);
         out += ' ';
      }
      // sometimes the same field again, under another key
      if (rng() % 3 == 0)
      {
         const gq::field_desc& f = type->fields[order[0]];
         out += "b" + std::to_string(alias++) + ":" + std::string{f.name};
         if (f.type.named->kind == gq::type_kind::object)
            out += random_set(f.type.named, rng, alias);
      }
      return out + "}";
   }

   std::string random_query(std::mt19937& rng)
   {
      static const char* const roots[] = {
         R"(token(tokenId:"%d"))",
         R"(userSettings(user:"alice"))",
         R"(userBalances(user:"alice",first:%d))",
         R"(userBalances(user:"alice",last:%d,after:"1"))",
         R"(userBalances(user:"bob"))",
         R"(userPending(user:"alice"))",
         R"(userPending(user:"alice",tokenId:%d))",
         R"(balChanges(tokenId:1,account:"alice",last:%d))",
         R"(balChanges(tokenId:1,account:"alice",counterParties:["bob"],action:"credited",first:%d))",
         R"(balChanges(tokenId:1,account:"alice",counterParties:[],memo:null,first:300))",
      };
      std::string out   = "{";
      int         alias = 0;
      for (std::size_t n = 1 + rng() % 3, i = 0; i < n; ++i)
      {
         const std::size_t r = rng() % std::size(roots);
         char              call[160];
         std::snprintf(call, sizeof call, roots[r], static_cast<int>(rng() % 5));
         std::string_view name{call};
         name = name.substr(0, name.find('('));
         const gq::field_desc* f = nullptr;
         for (std::uint16_t k = 0; k < api::desc.query->field_count; ++k)
            if (api::desc.query->fields[k].name == name)
               f = &api::desc.query->fields[k];
         out += "r" + std::to_string(i) + ":" + call + random_set(f->type.named, rng, alias) + " ";
      }
      return out + "}";
   }

   // ── Timing ───────────────────────────────────────────────────────────
   template <typename F>
   double ns_per_call(F&& f)
   {
      using clock = std::chrono::steady_clock;
      double best = 1e300;
      for (int trial = 0; trial < 5; ++trial)
      {
         std::size_t iterations = 1;
         for (;;)
         {
            const auto start = clock::now();
            for (std::size_t i = 0; i < iterations; ++i)
               f();
            const double ns = std::chrono::duration<double, std::nano>(clock::now() - start).count();
            if (ns > 5e7)
            {
               best = std::min(best, ns / static_cast<double>(iterations));
               break;
            }
            iterations *= 4;
         }
      }
      return best;
   }

   std::vector<query_case> real_queries()
   {
      const std::string token_summary = "id symbol precision iconHash owner settings { untransferable }";
      return {
         {"fetch_token", "Tokens/plugin/src/query/fetch_token.rs",
          R"(query {
        	token(tokenId: "2") {
        		precision
        		id
        		nftId
        		currentSupply
        		maxIssuedSupply
                symbol
                owner
                settings {
                    untransferable
                }
        	}
        })"},
         {"userBalances", "shared-ui/lib/graphql/tokens.ts",
          R"({
    userBalances(user: "alice") {
        nodes {
            tokenId
            balance
            symbol
            precision
            account
        }
    }
})"},
         {"tokenMeta", "Homepage tokens/lib/graphql/ui.ts",
          R"({
        token(tokenId: "1") {
            id
            owner
            settings {
                untransferable
                unrecallable
            }
        }
    })"},
         {"balChanges", "Homepage tokens/lib/graphql/ui.ts",
          R"({
        balChanges(tokenId: 1, account: "alice") {
            nodes {
                tokenId
                account
                counterParty
                action
                amount
                memo
            }
        }
    })"},
         {"userPending", "Homepage tokens/lib/graphql/ui.ts",
          R"({
        userPending(user: "alice", tokenId:2) {
            nodes {
                sharedBal {
                    token {
                        )" + token_summary + R"(
                    }
                    balance
                    creditor
                    debitor
                }
            }
        }
    })"},
         {"userSettings", "Homepage tokens/lib/graphql/ui.ts",
          R"({
        userSettings(user: "alice") {
            settings {
                autoDebit
            }
        }
    })"},
         {"explorer balChanges", "Explorer/ui/src/lib/user-queries.ts",
          R"({ balChanges(tokenId: 1, account: "alice", last: 25) {
            edges { node {
                block { blockNum blockTime }
                tokenId account counterParty action amount memo
            } }
        } })"},
         {"explorer userPending", "Explorer/ui/src/lib/user-queries.ts",
          R"({ userPending(user: "alice", first: 50) {
            nodes { sharedBal {
                token { id symbol precision }
                balance creditor debitor
            } }
        } })"},
         // Not from psibase: what the schema also allows, to cover a cursor
         // page, pageInfo, a list argument, a string filter and aliases.
         {"(synthetic) paged+filtered", "-",
          R"({ page: balChanges(tokenId: 1, account: "alice", counterParties: ["bob", "carol"], action: "credited", first: 2, after: "0") {
            edges { cursor node { amount who: counterParty } }
            pageInfo { hasNextPage endCursor }
        } mine: userBalances(user: "alice", first: 300) { nodes { tokenId balance } } })"},
         {"(synthetic) denied", "-",
          R"({ userBalances(user: "bob") { nodes { tokenId } } token(tokenId: "3") { id } })"},
      };
   }
}  // namespace

int main(int argc, char** argv)
{
   const bool                    bench = argc > 1 && std::string_view{argv[1]} == "--bench";
   const std::vector<query_case> cases = real_queries();
   bool                          all_ok = true;

   // `--golden <file>`: the queries, their pql, the PSSZ response and the JSON
   // data, for another implementation to reproduce (the Rust psio::graphql
   // test reads it).
   if (argc > 2 && std::string_view{argv[1]} == "--golden")
   {
      const rt::Db    db = rt::make_db();
      const rt::Query root{&db, rt::acct("alice")};
      const auto      quoted = [](std::string_view text) {
         std::string out = "\"";
         for (char c : text)
            switch (c)
            {
               case '"': out += "\\\""; break;
               case '\\': out += "\\\\"; break;
               case '\n': out += "\\n"; break;
               case '\t': out += "\\t"; break;
               default: out += c;
            }
         return out + "\"";
      };
      const auto hex = [](std::span<const char> bytes) {
         std::string out;
         for (char c : bytes)
         {
            out += "0123456789abcdef"[static_cast<unsigned char>(c) >> 4];
            out += "0123456789abcdef"[static_cast<unsigned char>(c) & 15];
         }
         return out;
      };
      std::string file = "[\n";
      for (std::size_t i = 0; i < cases.size(); ++i)
      {
         gq::document           plan;
         std::vector<gq::error> errors;
         api::compile(cases[i].text, plan, errors);
         std::string response;
         api::execute(plan, root, response);
         const std::vector<char> bytes = encode(plan).bytes();
         pqln::context           ctx;
         std::vector<char>       wire;
         pqln::execute(ctx, bytes, root, wire);
         const std::size_t errors_at = response.rfind(",\"errors\":[");
         const std::string data =
            response.substr(8, (errors_at != std::string::npos ? errors_at : response.size() - 1) - 8);
         file += "  {\"name\": " + quoted(cases[i].name) + ", \"text\": " + quoted(cases[i].text) +
                 ", \"pql\": \"" + hex(bytes) + "\", \"pssz\": \"" + hex(wire) + "\", \"errors\": " +
                 std::to_string(ctx.errors.size()) + ", \"data\": " + quoted(data) + "}" +
                 (i + 1 < cases.size() ? ",\n" : "\n");
      }
      file += "]\n";
      if (FILE* f = std::fopen(argv[2], "wb"))
      {
         std::fwrite(file.data(), 1, file.size(), f);
         std::fclose(f);
      }
      return 0;
   }

   // ── 1. The real queries, both engines ───────────────────────────────
   {
      const rt::Db    db = rt::make_db();
      const rt::Query root{&db, rt::acct("alice")};
      std::printf("1. The r-tokens queries: text engine and pql engine give the same data\n");
      std::printf("   %-27s | %5s %5s %6s | %6s %6s %6s |\n", "query", "gql", "pql", "ratio", "json", "pssz", "ratio");
      outcome total;
      for (const query_case& c : cases)
      {
         const outcome o = check(root, c.text);
         if (!o.ok)
         {
            std::printf("   %-27s | FAILED: %s\n", c.name.c_str(), o.why.c_str());
            all_ok = false;
            continue;
         }
         total.gql += o.gql, total.pql += o.pql, total.json += o.json, total.pssz += o.pssz;
         std::printf("   %-27s | %5zu %5zu %5.2fx | %6zu %6zu %5.2fx | ok%s\n", c.name.c_str(), o.gql, o.pql,
                     double(o.pql) / double(o.gql), o.json, o.pssz, double(o.pssz) / double(o.json),
                     o.errors ? " (with a field error)" : "");
      }
      std::printf("   %-27s | %5zu %5zu %5.2fx | %6zu %6zu %5.2fx |\n", "total", total.gql, total.pql,
                  double(total.pql) / double(total.gql), total.json, total.pssz,
                  double(total.pssz) / double(total.json));
   }

   // ── 2. Random queries over the whole schema ─────────────────────────
   {
      const rt::Db      db = rt::make_db(2);
      const rt::Query   root{&db, rt::acct("alice")};
      std::mt19937      rng{20261130};
      const int         count = bench ? 300 : 3000;
      int               failed = 0;
      std::size_t       with_errors = 0;
      for (int i = 0; i < count; ++i)
      {
         const std::string text = random_query(rng);
         const outcome     o    = check(root, text);
         with_errors += o.errors != 0;
         if (!o.ok && failed++ < 5)
            std::printf("   FAILED: %s\n   %s\n", text.c_str(), o.why.c_str());
      }
      std::printf("\n2. %d random queries (random fields, order, aliases, repeated fields, arguments; %zu with a\n"
                  "   field error): %d failed\n",
                  count, with_errors, failed);
      all_ok = all_ok && failed == 0;
   }

   // ── 3. Malformed pql ────────────────────────────────────────────────
   {
      const rt::Db      db = rt::make_db();
      const rt::Query   root{&db, rt::acct("alice")};
      std::mt19937      rng{7};
      std::size_t       tried = 0, rejected = 0, ran = 0;
      pqln::context     ctx;
      std::vector<char> wire;
      for (const query_case& c : cases)
      {
         gq::document           plan;
         std::vector<gq::error> errors;
         api::compile(c.text, plan, errors);
         const std::vector<char> good = encode(plan).bytes();
         const auto              run  = [&](const std::vector<char>& bad) {
            // an exactly sized copy, so that the address sanitizer sees an overrun
            const std::vector<char> exact(bad.begin(), bad.end());
            wire.clear();
            ++tried;
            pqln::execute(ctx, exact, root, wire) ? ++ran : ++rejected;
         };
         for (std::size_t n = 0; n < good.size(); ++n)
            run(std::vector<char>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n)));
         for (std::size_t i = 0; i < good.size(); ++i)
            for (int bit = 0; bit < 8; ++bit)
            {
               std::vector<char> bad = good;
               bad[i]                = static_cast<char>(bad[i] ^ (1 << bit));
               run(bad);
            }
         for (int i = 0; i < (bench ? 200 : 4000); ++i)
         {
            std::vector<char> bad = good;
            for (int k = 1 + static_cast<int>(rng() % 4); k > 0; --k)
               bad[8 + rng() % (bad.size() - 8)] = static_cast<char>(rng());
            run(bad);
         }
      }
      std::printf("\n3. %zu malformed pql buffers (every truncation, every bit flip, random bytes): %zu rejected,\n"
                  "   %zu were still well-formed queries and ran. No crash, no out-of-bounds read.\n",
                  tried, rejected, ran);
   }

   // ── 4. Speed ────────────────────────────────────────────────────────
   if (bench)
   {
      const rt::Db    db = rt::make_db(20);  // 60 balances, 40 pending, 100 events
      const rt::Query root{&db, rt::acct("alice")};
      std::printf("\n4. Server time per request, ns (60 balances, 40 pending, 100 events)\n");
      std::printf("   %-27s | %9s %9s %9s | %7s %7s | %9s %9s | %7s %7s\n", "query", "text", "plan", "pql", "vs text",
                  "vs plan", "cl.encode", "cl.decode", "json B", "pssz B");
      double sum_text = 0, sum_plan = 0, sum_pql = 0;
      for (const query_case& c : cases)
      {
         gq::document           plan;
         std::vector<gq::error> errors;
         api::compile(c.text, plan, errors);
         const pql               q     = encode(plan);
         const std::vector<char> bytes = q.bytes();
         std::string             json;
         std::vector<char>       wire;
         pqln::context           ctx;

         // server, today: the query text arrives, the JSON leaves
         const double text = ns_per_call([&] {
            json.clear();
            api::run(root, c.text, json);
         });
         // server with a cached plan (not what a wasm query service has)
         const double planned = ns_per_call([&] {
            json.clear();
            api::execute(plan, root, json);
         });
         // server, pql: the units arrive, the PSSZ leaves
         const double native = ns_per_call([&] {
            wire.clear();
            pqln::execute(ctx, bytes, root, wire);
         });
         // client: text -> pql, and PSSZ -> JSON text (the response type is
         // derived once per query and reused)
         const double client_encode = ns_per_call([&] {
            gq::document           p;
            std::vector<gq::error> e;
            api::compile(c.text, p, e);
            volatile std::size_t n = encode(p).bytes().size();
            (void)n;
         });
         json.clear();
         api::execute(plan, root, json);
         wire.clear();
         pqln::execute(ctx, bytes, root, wire);
         psio::SchemaBuilder builder;
         const psio::AnyType type   = pqln::derive_response<rt::Query>(ctx, q.keys, builder);
         const psio::Schema  schema = std::move(builder).build();
         std::string         decoded;
         const double        client_decode = ns_per_call([&] {
            decoded.clear();
            (void)psio::pssz_ir::pssz_to_json(schema, type, psio::ijson{}, std::span<const char>{wire}, decoded, nullptr,
                                              &handlers());
         });
         sum_text += text, sum_plan += planned, sum_pql += native;
         std::printf("   %-27s | %9.0f %9.0f %9.0f | %6.1fx %6.1fx | %9.0f %9.0f | %7zu %7zu\n", c.name.c_str(), text,
                     planned, native, text / native, planned / native, client_encode, client_decode, json.size(),
                     wire.size());
      }
      std::printf("   %-27s | %9.0f %9.0f %9.0f | %6.1fx %6.1fx |\n", "sum", sum_text, sum_plan, sum_pql,
                  sum_text / sum_pql, sum_plan / sum_pql);
   }

   std::printf("\n%s\n", all_ok ? "ALL CHECKS PASSED" : "SOME CHECKS FAILED");
   return all_ok ? 0 : 1;
}
