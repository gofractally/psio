#pragma once
// The model of psibase's tokens query service that the pql tests use: the
// same types, slots and rows as the Rust test's model
// (rust/psio/tests/graphql_rtokens.rs), so the two libraries can be checked
// against each other.

#include <psio/graphql.hpp>
#include <psio/name.hpp>
#include <psio/pssz.hpp>
#include <psio/pssz_view.hpp>

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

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

// Tuples, maps, sets and ids: the same types and values as the Rust test's
// model (rust/psio/tests/graphql_shapes.rs), which requires of its own
// service the schema and the answers recorded here.
namespace shp
{
   struct Tag
   {
      std::string   label;
      std::uint32_t weight = 0;
   };
   PSIO_REFLECT(Tag, label, weight)

   struct Shapes
   {
      // IDs: an integer is its digits, a string is itself.
      std::uint64_t                id = 0;
      std::string                  key;
      std::int32_t                 serial = 0;
      std::optional<std::uint64_t> parent;
      // A tuple (a pair) of one type: a list.
      std::tuple<std::int32_t, std::int32_t>                 range{};
      std::pair<std::string, std::string>                    names;
      std::tuple<Tag, Tag, Tag>                              podium;
      std::optional<std::pair<std::uint32_t, std::uint32_t>> window;
      std::vector<std::tuple<std::uint16_t, std::uint16_t>>  spans;
      // A map whose key and value are one type: a list of lists. A set: a list.
      std::map<std::string, std::string> aliases;
      std::set<std::uint32_t>            members;
      std::set<std::string>              labels;
      // A tuple of several types is the object Tuple_<A>_<B>, and a map a
      // list of them.
      std::tuple<std::uint32_t, std::string> entry{};
      std::map<std::string, std::uint32_t>   counts;
      std::map<std::uint32_t, Tag>           tagged;
      std::optional<std::tuple<std::string, std::optional<std::uint32_t>, std::vector<Tag>>> mixed;
   };
   PSIO_REFLECT(Shapes, id, key, serial, parent, range, names, podium, window, spans, aliases, members, labels,
                entry, counts, tagged, mixed)
   PSIO_FIELD_ATTRS(Shapes, id, psio::graphql::id)
   PSIO_FIELD_ATTRS(Shapes, key, psio::graphql::id)
   PSIO_FIELD_ATTRS(Shapes, serial, psio::graphql::id)
   PSIO_FIELD_ATTRS(Shapes, parent, psio::graphql::id)

   struct Query
   {
      Shapes              full;
      Shapes              bare;  // every container empty, every optional absent
      std::vector<Shapes> all;
   };
   PSIO_REFLECT(Query, full, bare, all)

   inline Query make_query()
   {
      Shapes full;
      full.id      = 18'446'744'073'709'551'615ull;
      full.key     = "k-1";
      full.serial  = -42;
      full.parent  = 7;
      full.range   = {-3, 9};
      full.names   = {"first", ""};
      full.podium  = {Tag{"gold", 1}, Tag{"silver", 2}, Tag{"bronze", 3}};
      full.window  = std::pair<std::uint32_t, std::uint32_t>{10, 20};
      full.spans   = {{1, 2}, {3, 4}, {65535, 0}};
      full.aliases = {{"b", "bee"}, {"a", "ay"}, {"", "empty"}};
      full.members = {30, 10, 20};
      full.labels  = {"y", "x", ""};
      full.entry   = {5, "five"};
      full.counts  = {{"two", 2}, {"one", 1}};
      full.tagged  = {{9, Tag{"nine", 90}}, {4, Tag{"four", 40}}};
      full.mixed   = std::tuple<std::string, std::optional<std::uint32_t>, std::vector<Tag>>{
         "m", std::nullopt, {Tag{"t", 1}}};
      Shapes bare;
      bare.key = "";
      Shapes other = full;
      other.id     = 2;
      other.parent.reset();
      other.window.reset();
      other.mixed  = std::tuple<std::string, std::optional<std::uint32_t>, std::vector<Tag>>{"n", 8, {}};
      return {full, bare, {full, bare, other}};
   }
}  // namespace shp

// ── Rows held as values and as their stored bytes ───────────────────────
//
// One model with three roots: `Decoded` resolves to the values, `Stored` to
// their PSSZ bytes (psio::graphql::stored<T>: what a table row is) and
// `Viewed` to views of those bytes (psio::pssz_view<T>). The three publish
// one schema and give one answer to every query; the last two copy from the
// rows and decode nothing (pql.hpp "Stored rows"). The Rust test with this
// shape is rust/psio/tests/graphql_views.rs.
namespace vw
{
   struct Tag
   {
      std::string   label;
      std::uint16_t weight = 0;
   };
   PSIO_REFLECT(Tag, label, weight)
   // A later version of Tag's row: one more field at the end.
   struct TagV2
   {
      std::string                  label;
      std::uint16_t                weight = 0;
      std::optional<std::uint32_t> added;
   };
   PSIO_REFLECT(TagV2, label, weight, added)

   enum class Kind : std::uint8_t
   {
      plain,
      special,
   };
   PSIO_REFLECT_ENUM(Kind, plain, special)

   // A row with a computed field: a selection is never the whole record.
   struct Row
   {
      std::uint64_t                id = 0;
      std::string                  name;
      std::uint8_t                 small = 0;
      std::vector<Tag>             tags;
      std::vector<std::uint32_t>   numbers;
      Tag                          main;
      double                       ratio = 0;
      bool                         flag  = false;
      rt::AccountNumber            owner;
      std::vector<std::uint8_t>    blob;
      std::vector<std::string>     labels;
      std::optional<std::string>   note;
      std::optional<Tag>           extra;
      std::optional<std::uint32_t> rev;

      std::string shout(std::uint32_t times) const
      {
         std::string out;
         for (std::uint32_t i = 0; i < times; ++i)
            for (const char ch : name)
               out += static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
         return out;
      }
   };
   PSIO_REFLECT(Row, id, name, small, tags, numbers, main, ratio, flag, owner, blob, labels, note, extra, rev,
                method(shout, times))

   // A row of fields only: a selection of all of them, in order, is the row.
   struct Item
   {
      std::uint64_t                id = 0;
      std::string                  name;
      std::string                  owner;
      std::vector<Tag>             tags;
      std::uint32_t                count = 0;
      Tag                          main;
      std::vector<std::uint32_t>   numbers;
      std::optional<Tag>           best;
      std::optional<std::string>   note;
      std::optional<std::uint32_t> rev;
   };
   PSIO_REFLECT(Item, id, name, owner, tags, count, main, numbers, best, note, rev)

   // ... with leaves that need a look before they are copied: a float (not
   // finite: no text), a bool, an enum, a custom scalar, text.
   struct Reading
   {
      std::uint32_t                           at = 0;
      double                                  value = 0;
      rt::AccountNumber                       by;
      Kind                                    kind = Kind::plain;
      bool                                    ok   = false;
      std::vector<std::optional<std::string>> holes;
      std::vector<std::vector<Tag>>           groups;
   };
   PSIO_REFLECT(Reading, at, value, by, kind, ok, holes, groups)

   struct Data
   {
      std::vector<Row>     rows;
      std::vector<Item>    items;
      std::vector<Reading> readings;
   };
   struct Bytes
   {
      std::vector<std::vector<char>> rows, items, readings;
      std::vector<char>              tag_v2;
   };

   inline Data make_data(std::size_t count = 9)
   {
      Data d;
      for (std::size_t i = 0; i < count; ++i)
      {
         Row r;
         r.id    = 1000 + i;
         r.name  = "row " + std::to_string(i);
         r.small = static_cast<std::uint8_t>(i);
         for (std::size_t t = 0; t < i % 3; ++t)
            r.tags.push_back({"t" + std::to_string(t), static_cast<std::uint16_t>(t)});
         for (std::uint32_t n = 0; n < i % 4; ++n)
            r.numbers.push_back(n * 7);
         r.main  = {"main", 7};
         r.ratio = static_cast<double>(i) / 2;
         r.flag  = i % 2 == 1;
         r.owner = rt::acct(i % 2 ? "alice" : "bob");
         r.blob.assign(i % 5, static_cast<std::uint8_t>(0xA0 + i));
         for (std::size_t l = 0; l < i % 3; ++l)
            r.labels.push_back(l ? "label" : "");
         if (i % 2 == 0)
            r.note = "note " + std::to_string(i);
         if (i % 3 == 0)
            r.extra = Tag{"x", static_cast<std::uint16_t>(i)};
         if (i % 4 == 1)
            r.rev = static_cast<std::uint32_t>(i);
         d.rows.push_back(std::move(r));

         Item it;
         it.id    = i;
         it.name  = i == 4 ? "caf\xC3\xA9 " + std::to_string(i) : "item number " + std::to_string(i);
         it.owner = "owner" + std::to_string(i % 17);
         for (std::size_t t = 0; t < 1 + i % 3; ++t)
            it.tags.push_back({"tag" + std::to_string(t), static_cast<std::uint16_t>(t)});
         it.count = static_cast<std::uint32_t>(i * 3);
         it.main  = {i % 2 ? "m" : "", static_cast<std::uint16_t>(i)};
         for (std::uint32_t n = 0; n < i % 3; ++n)
            it.numbers.push_back(n);
         if (i % 3 == 1)
            it.best = Tag{"best", 1};
         if (i % 2 == 0)
            it.note = i % 4 == 0 ? "" : "a note about this item";
         if (i % 5 == 2)
            it.rev = static_cast<std::uint32_t>(i);
         d.items.push_back(std::move(it));

         Reading g;
         g.at    = static_cast<std::uint32_t>(i);
         g.value = static_cast<double>(i) * 1.25;
         g.by    = rt::acct(i % 2 ? "carol" : "dave");
         g.kind  = i % 3 == 0 ? Kind::special : Kind::plain;
         g.ok    = i % 2 == 0;
         for (std::size_t h = 0; h < i % 4; ++h)
            g.holes.push_back(h % 2 ? std::optional<std::string>{"h" + std::to_string(h)} : std::nullopt);
         for (std::size_t k = 0; k < i % 3; ++k)
            g.groups.push_back(std::vector<Tag>(k, Tag{"g", static_cast<std::uint16_t>(k)}));
         d.readings.push_back(std::move(g));
      }
      return d;
   }
   inline Bytes make_bytes(const Data& d)
   {
      Bytes b;
      for (const auto& r : d.rows)
         b.rows.push_back(psio::to_pssz(r));
      for (const auto& r : d.items)
         b.items.push_back(psio::to_pssz(r));
      for (const auto& r : d.readings)
         b.readings.push_back(psio::to_pssz(r));
      b.tag_v2 = psio::to_pssz(TagV2{"later", 9, 5});
      return b;
   }

   template <typename T>
   using stored_view = psio::view<T, psio::pssz, psio::storage::const_borrow>;
   template <typename T>
   using stored_row = psio::graphql::stored<T>;

   // The rows as values.
   struct Decoded
   {
      const Data* d = nullptr;

      const std::vector<Row>&     rows() const { return d->rows; }
      const std::vector<Item>&    items() const { return d->items; }
      const std::vector<Reading>& readings() const { return d->readings; }
      std::optional<Row>          row(std::uint32_t at) const
      {
         return at < d->rows.size() ? std::optional<Row>{d->rows[at]} : std::nullopt;
      }
      std::optional<Item> item(std::uint32_t at) const
      {
         return at < d->items.size() ? std::optional<Item>{d->items[at]} : std::nullopt;
      }
      std::optional<Reading> reading(std::uint32_t at) const
      {
         return at < d->readings.size() ? std::optional<Reading>{d->readings[at]} : std::nullopt;
      }
      Tag tag() const { return {"later", 9}; }
   };
   PSIO_REFLECT(Decoded, attr(d, psio::graphql::hidden), method(rows), method(items), method(readings),
                method(row, at), method(item, at), method(reading, at), method(tag))

   // The rows as stored bytes.
   struct Stored
   {
      const Bytes* b = nullptr;

      template <typename S>
      static std::vector<S> all(const std::vector<std::vector<char>>& rows)
      {
         std::vector<S> out;
         for (const auto& bytes : rows)
            out.push_back(S{std::span<const char>{bytes}});
         return out;
      }
      template <typename S>
      static std::optional<S> one(const std::vector<std::vector<char>>& rows, std::uint32_t at)
      {
         if (at >= rows.size())
            return std::nullopt;
         return S{std::span<const char>{rows[at]}};
      }
      std::vector<stored_row<Row>>       rows() const { return all<stored_row<Row>>(b->rows); }
      std::vector<stored_row<Item>>      items() const { return all<stored_row<Item>>(b->items); }
      std::vector<stored_row<Reading>>   readings() const { return all<stored_row<Reading>>(b->readings); }
      std::optional<stored_row<Row>>     row(std::uint32_t at) const { return one<stored_row<Row>>(b->rows, at); }
      std::optional<stored_row<Item>>    item(std::uint32_t at) const { return one<stored_row<Item>>(b->items, at); }
      std::optional<stored_row<Reading>> reading(std::uint32_t at) const
      {
         return one<stored_row<Reading>>(b->readings, at);
      }
      // A row written by a later version of the type.
      stored_row<Tag> tag() const { return {std::span<const char>{b->tag_v2}}; }
   };
   PSIO_REFLECT(Stored, attr(b, psio::graphql::hidden), method(rows), method(items), method(readings),
                method(row, at), method(item, at), method(reading, at), method(tag))

   // The rows as views of the stored bytes (bytes that are known to be rows:
   // a view of a record looks at its header where it is constructed).
   struct Viewed
   {
      const Bytes* b = nullptr;

      std::vector<stored_view<Row>>       rows() const { return Stored::all<stored_view<Row>>(b->rows); }
      std::vector<stored_view<Item>>      items() const { return Stored::all<stored_view<Item>>(b->items); }
      std::vector<stored_view<Reading>>   readings() const { return Stored::all<stored_view<Reading>>(b->readings); }
      std::optional<stored_view<Row>>     row(std::uint32_t at) const { return Stored::one<stored_view<Row>>(b->rows, at); }
      std::optional<stored_view<Item>>    item(std::uint32_t at) const
      {
         return Stored::one<stored_view<Item>>(b->items, at);
      }
      std::optional<stored_view<Reading>> reading(std::uint32_t at) const
      {
         return Stored::one<stored_view<Reading>>(b->readings, at);
      }
      stored_view<Tag> tag() const { return stored_view<Tag>{std::span<const char>{b->tag_v2}}; }
   };
   PSIO_REFLECT(Viewed, attr(b, psio::graphql::hidden), method(rows), method(items), method(readings),
                method(row, at), method(item, at), method(reading, at), method(tag))
}  // namespace vw

template <>
struct psio::graphql::type_name<vw::Viewed>
{
   static constexpr std::string_view value = "Query";
};

template <>
struct psio::graphql::type_name<vw::Decoded>
{
   static constexpr std::string_view value = "Query";
};
template <>
struct psio::graphql::type_name<vw::Stored>
{
   static constexpr std::string_view value = "Query";
};
