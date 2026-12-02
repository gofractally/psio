#pragma once
//
// psio/graphql/pql_client.hpp — the client side of pql: GraphQL text to a
// pql request, and the PSSZ answer to the GraphQL JSON response, from
// nothing but the bytes of the schema a service publishes.
//
//    auto schema = pql::read_schema(schema_bytes);                 // published_schema
//    auto query  = pql::compile(*schema, text, {.variables = R"({"id":5})"});
//    auto answer = send(*query->request());                         // bytes
//    auto json   = pql::read_answer(*schema, *query, answer);      // {"data":...}
//
// or, over a transport that carries bytes, `pql::client`.
//
// A query compiled once and used for many requests (docs/pql.md, 3 and 4):
//
//    auto query = pql::prepare(*schema, "query($id: Int!) { item(id: $id) { name } }");
//    auto body  = pql::request(*schema, *query, R"({"id":5})");    // per request: no parsing
//    auto json  = pql::read_answer(*schema, *query, send(*body));
//
// This is a port of the Rust client (rust/psio/src/graphql/compile.rs and
// the `Client` of service.rs) and writes the same bytes: the request for a
// text is the request the Rust client sends, and the response read from an
// answer is the same text. Everything that needs names happens here, once
// per query: fields are resolved to slots, aliases become the response keys
// the client keeps, fragments are expanded, `@skip` / `@include` are
// decided, variables are substituted, and each argument value becomes the
// PSSZ of its type (pql.hpp describes the units).
//
// Nothing here throws for bad input: a text that does not compile is a
// `compile_error`, an answer that cannot be read is an error string.
// Recursion is bounded (selection sets 32 deep after the parser's 64).
//
// Also here: the schema as SDL (to_sdl) and a compiled query back as
// GraphQL text (to_graphql).
//
// Introspection (`__schema`, `__type`) is answered here too, from the
// schema: is_introspection() / introspect(), and the client does it for a
// query that is one. Not here: interfaces and subscriptions.

#include <psio/graphql/parser.hpp>
#include <psio/graphql/pql.hpp>
#include <psio/graphql/pql_schema.hpp>
#include <psio/json.hpp>
#include <psio/json_value.hpp>
#include <psio/pssz.hpp>
#include <psio/pssz_ir.hpp>
#include <psio/pssz_ir_custom.hpp>
#include <psio/pssz_ir_json.hpp>
#include <psio/pssz_transcode.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace psio::graphql::pql
{
   // A place in the query text. Both numbers are 1-based; `column` counts
   // Unicode scalar values.
   struct position
   {
      std::uint32_t line   = 0;
      std::uint32_t column = 0;
      friend bool   operator==(const position&, const position&) = default;
   };

   struct compile_error
   {
      std::string   message;
      std::uint32_t line   = 0;
      std::uint32_t column = 0;

      // "<message> (line L, column C)": what a client reports for the query.
      std::string to_string() const
      {
         return message + " (line " + std::to_string(line) + ", column " + std::to_string(column) + ")";
      }
   };

   struct compile_options
   {
      // Names the operation when the document has several.
      std::optional<std::string> operation_name{};
      // The `variables` of the request: the text of a JSON object (or empty,
      // or `null`: none).
      std::string_view variables{};
      const ::psio::pssz_ir::CustomHandlers* handlers = nullptr;
   };

   struct read_options
   {
      const ::psio::pssz_ir::CustomHandlers* handlers = nullptr;
      // Every 64-bit integer a JSON number (psio::json) instead of the
      // I-JSON rule (a string beyond 2^53 - 1).
      bool plain = false;
      // What reading the answer may do (pssz_ir::read_limits), counted down
      // in the object pointed to: one object given to several read_answer
      // calls is one budget for all of them. Null: the defaults, for this
      // answer alone. An answer and the schema it is read with come from a
      // service the caller does not control, so there is no way to leave
      // the limits out by accident; point to `read_limits::none()` for a
      // service that is the caller's own. An answer refused under them is
      // an error whose text is pssz_ir::read_limit_message.
      ::psio::pssz_ir::read_limits* limits = nullptr;
   };

   namespace client_detail
   {
      // What read_answer prepares once for a query and keeps in it: the
      // reader of its response data (pssz_transcode.hpp), for the schema
      // and the handlers it was prepared with. It holds no pointer into
      // either; the two addresses only say whom it was prepared for.
      struct answer_reader
      {
         const ::psio::Schema*                  schema;
         const ::psio::pssz_ir::CustomHandlers* handlers;
         ::psio::pssz_ir::JsonTranscoder        transcoder;

         answer_reader(const ::psio::Schema& schema, const ::psio::AnyType& response,
                       const ::psio::pssz_ir::CustomHandlers* handlers)
             : schema(&schema), handlers(handlers), transcoder(schema, response, handlers)
         {
         }
      };

      // Where a query keeps its answer_reader. Copies of the query share
      // the reader; reading answers to one query from several threads is as
      // safe as it was (the slot is locked for the time of a pointer copy).
      class reader_slot
      {
         mutable std::atomic_flag                     busy_{};
         mutable std::shared_ptr<const answer_reader> held_{};

         struct lock
         {
            std::atomic_flag& flag;
            explicit lock(std::atomic_flag& flag) : flag(flag)
            {
               while (flag.test_and_set(std::memory_order_acquire))
               {
               }
            }
            ~lock() { flag.clear(std::memory_order_release); }
         };

        public:
         reader_slot() = default;
         reader_slot(const reader_slot& other) : held_(other.get()) {}
         reader_slot& operator=(const reader_slot& other)
         {
            if (this != &other)
               set(other.get());
            return *this;
         }
         std::shared_ptr<const answer_reader> get() const
         {
            const lock guard{busy_};
            return held_;
         }
         void set(std::shared_ptr<const answer_reader> reader) const
         {
            const lock guard{busy_};
            held_.swap(reader);
         }
      };
   }  // namespace client_detail

   // One parameter of a prepared query (prepare()): a variable of its text
   // whose value each request gives.
   struct parameter
   {
      std::string     name;       // the variable's name, without the `$`
      std::string     type_name;  // the GraphQL type of the arguments it is given to, without the outer `!`
      ::psio::AnyType type;       // the wire type of its value
      // Declared non-null (`$id: Int!`): null is not a value of it, and a
      // request must give it one unless it has a default.
      bool required = false;
      // Null is a value a request may give it: it was not declared
      // non-null, and no argument it is given to is required.
      bool nullable = false;
      // A request that gives no value gets the default, which is in the query.
      bool has_default = false;
      friend bool operator==(const parameter&, const parameter&) = default;
   };

   // A query ready to send, and what is needed to read its answer.
   // What a client is told when a request is asked for of a query with
   // parameters and no values: every client says it in these words.
   inline constexpr std::string_view needs_values = "the query has parameters: a request needs their values";

   struct compiled_query
   {
      std::vector<char>          pql;        // the bytes a service executes
      std::vector<std::string>   keys;       // the response key of each field unit, in order
      std::vector<std::uint32_t> units;      // the unit index of each field, in the same order
      std::vector<position>      positions;  // where each field is in the query text
      ::psio::AnyType            response;   // the type of the response data
      std::uint64_t              signature = signature_start;
      // The parameters of a prepared query (prepare()), in the order a
      // request gives their values (request()). Empty for a query whose
      // arguments are all in it.
      std::vector<parameter>     parameters{};
      // read_answer's reader of `response`, prepared with the first answer
      // and kept for the next ones. It is for the schema the query was
      // compiled against and for `response` as it was then: a caller that
      // changes either afterwards compiles the query again (or assigns
      // `reader = {}`).
      client_detail::reader_slot reader{};

      // The request body: the signature, little-endian, then the pql. A
      // query with parameters has no request without their values
      // (pql::request() makes one): it is refused here, not sent short.
      std::expected<std::vector<char>, std::string> request() const
      {
         if (pql.size() > 3 && pql[3] != 0)
            return std::unexpected(std::string{needs_values});
         return signed_query();
      }
      // The signature, then the query: what every request starts with.
      std::vector<char> signed_query() const
      {
         std::vector<char> out;
         out.reserve(8 + pql.size());
         for (int i = 0; i < 8; ++i)
            out.push_back(static_cast<char>((signature >> (8 * i)) & 0xFF));
         out.insert(out.end(), pql.begin(), pql.end());
         return out;
      }
   };

   namespace client_detail
   {
      inline constexpr std::size_t max_depth_c = static_cast<std::size_t>(max_depth);
      // Selections one compilation may visit (fragments expanded): past
      // this the query is refused rather than expanded without end.
      inline constexpr std::size_t max_work = std::size_t{1} << 20;

      inline constexpr std::string_view other_definitions =
         "the query was compiled for other definitions of the fields it uses";

      inline void json_string(std::string_view text, std::string& out)
      {
         out.push_back('"');
         for (const char c : text)
         {
            switch (c)
            {
               case '"': out += "\\\""; break;
               case '\\': out += "\\\\"; break;
               case '\n': out += "\\n"; break;
               case '\r': out += "\\r"; break;
               case '\t': out += "\\t"; break;
               default:
                  if (static_cast<unsigned char>(c) < 0x20)
                  {
                     out += "\\u00";
                     out += "0123456789abcdef"[static_cast<unsigned char>(c) >> 4];
                     out += "0123456789abcdef"[static_cast<unsigned char>(c) & 15];
                  }
                  else
                     out.push_back(c);
            }
         }
         out.push_back('"');
      }

      // Well-formed UTF-8 (no overlong forms, no surrogates, at most U+10FFFF).
      inline bool valid_utf8(std::string_view s) noexcept
      {
         const auto*       p   = reinterpret_cast<const unsigned char*>(s.data());
         const auto* const end = p + s.size();
         while (p < end)
         {
            const unsigned char c = *p;
            if (c < 0x80)
            {
               ++p;
               continue;
            }
            std::size_t   n   = 0;
            unsigned char lo  = 0x80, hi = 0xBF;
            if (c >= 0xC2 && c <= 0xDF)
               n = 1;
            else if (c >= 0xE0 && c <= 0xEF)
            {
               n = 2;
               if (c == 0xE0)
                  lo = 0xA0;
               if (c == 0xED)
                  hi = 0x9F;
            }
            else if (c >= 0xF0 && c <= 0xF4)
            {
               n = 3;
               if (c == 0xF0)
                  lo = 0x90;
               if (c == 0xF4)
                  hi = 0x8F;
            }
            else
               return false;
            if (static_cast<std::size_t>(end - p) <= n)
               return false;
            if (p[1] < lo || p[1] > hi)
               return false;
            for (std::size_t i = 2; i <= n; ++i)
               if (p[i] < 0x80 || p[i] > 0xBF)
                  return false;
            p += n + 1;
         }
         return true;
      }

      // Line and column of a source offset: a line ends at \n, \r or \r\n;
      // a column is one Unicode scalar value.
      class locator
      {
         std::string_view           src_;
         std::vector<std::uint32_t> starts_;

        public:
         explicit locator(std::string_view src) : src_(src) {}
         position at(std::uint32_t pos)
         {
            if (starts_.empty())
            {
               starts_.push_back(0);
               for (std::size_t i = 0; i < src_.size(); ++i)
                  if (src_[i] == '\n' || (src_[i] == '\r' && !(i + 1 < src_.size() && src_[i + 1] == '\n')))
                     starts_.push_back(static_cast<std::uint32_t>(i + 1));
            }
            if (pos > src_.size())
               pos = static_cast<std::uint32_t>(src_.size());
            std::size_t lo = 0, hi = starts_.size();
            while (hi - lo > 1)
            {
               const std::size_t mid = lo + (hi - lo) / 2;
               (starts_[mid] <= pos ? lo : hi) = mid;
            }
            std::uint32_t column = 1;
            for (std::uint32_t i = starts_[lo]; i < pos; ++i)
               if ((static_cast<unsigned char>(src_[i]) & 0xC0) != 0x80)
                  ++column;
            return position{static_cast<std::uint32_t>(lo + 1), column};
         }
      };

      // ── Input values ───────────────────────────────────────────────────
      struct value
      {
         enum class kind : std::uint8_t
         {
            variable,
            integer,
            floating,
            string,
            boolean,
            null,
            enumeration,
            list,
            object,
         };
         kind        k    = kind::null;
         bool        flag = false;
         std::string text{};  // a variable's name, a number's characters, a string, an enum value
         // List elements (no names), object members. The element is a type
         // of its own, defined below: a std::pair of a type that is not yet
         // complete cannot be the element of a member vector under
         // libstdc++ (Clang on Linux), though libc++ and GCC accept it.
         struct entry;
         std::vector<entry> items;
      };
      struct value::entry
      {
         std::string first{};
         value       second{};
         entry() = default;
         entry(std::string name, value held) : first(std::move(name)), second(std::move(held)) {}
      };

      using variables_map = std::map<std::string, value, std::less<>>;

      // A finite double as Rust's serde_json writes it (the shortest digits
      // that read back, a ".0" on an integral value, an exponent beyond
      // 16 digits or below 1e-5).
      inline std::string float_text(double v)
      {
         char             buffer[64];
         const auto       res = std::to_chars(buffer, buffer + sizeof buffer, v, std::chars_format::scientific);
         std::string_view s{buffer, static_cast<std::size_t>(res.ptr - buffer)};
         std::string      out;
         if (!s.empty() && s[0] == '-')
         {
            out.push_back('-');
            s.remove_prefix(1);
         }
         const auto e = s.find('e');
         if (e == std::string_view::npos)
            return std::string{buffer, static_cast<std::size_t>(res.ptr - buffer)};
         std::string digits;
         for (const char c : s.substr(0, e))
            if (c != '.')
               digits.push_back(c);
         int              exponent = 0;
         std::string_view et       = s.substr(e + 1);
         if (!et.empty() && et[0] == '+')
            et.remove_prefix(1);
         std::from_chars(et.data(), et.data() + et.size(), exponent);
         const int len = static_cast<int>(digits.size());
         const int kk  = exponent + 1;  // digits before the decimal point
         const int k   = kk - len;      // the value is digits x 10^k
         if (k >= 0 && kk <= 16)
         {
            out += digits;
            out.append(static_cast<std::size_t>(k), '0');
            out += ".0";
         }
         else if (kk > 0 && kk <= 16)
         {
            out.append(digits, 0, static_cast<std::size_t>(kk));
            out.push_back('.');
            out.append(digits, static_cast<std::size_t>(kk), std::string::npos);
         }
         else if (kk > -5 && kk <= 0)
         {
            out += "0.";
            out.append(static_cast<std::size_t>(-kk), '0');
            out += digits;
         }
         else
         {
            out.push_back(digits[0]);
            if (len > 1)
            {
               out.push_back('.');
               out.append(digits, 1, std::string::npos);
            }
            out.push_back('e');
            out += std::to_string(kk - 1);
         }
         return out;
      }

      inline bool from_json_value(const ::psio::json_value& in, value& out, std::size_t depth, std::string& why)
      {
         if (depth > 128)
         {
            why = "recursion limit exceeded";
            return false;
         }
         if (in.is_null())
            out.k = value::kind::null;
         else if (const bool* b = in.as_bool())
         {
            out.k    = value::kind::boolean;
            out.flag = *b;
         }
         else if (const auto* n = in.as_number())
         {
            const std::string& t        = n->text;
            const bool         integral = t.find_first_of(".eE") == std::string::npos;
            const bool         negative = !t.empty() && t[0] == '-';
            if (integral && t != "-0" && (negative ? n->as_int64().has_value() : n->as_uint64().has_value()))
            {
               out.k    = value::kind::integer;
               out.text = t;
            }
            else
            {
               const double d = n->as_double();
               if (!std::isfinite(d))
               {
                  why = "number out of range";
                  return false;
               }
               out.k    = value::kind::floating;
               out.text = float_text(d);
            }
         }
         else if (const auto* s = in.as_string())
         {
            out.k    = value::kind::string;
            out.text = *s;
         }
         else if (const auto* a = in.as_array())
         {
            out.k = value::kind::list;
            out.items.reserve(a->size());
            for (const auto& item : *a)
            {
               out.items.emplace_back();
               if (!from_json_value(item, out.items.back().second, depth + 1, why))
                  return false;
            }
         }
         else if (const auto* o = in.as_object())
         {
            // Members by name, the last value of a repeated one.
            out.k = value::kind::object;
            std::map<std::string_view, const ::psio::json_value*> members;
            for (const auto& m : *o)
               members[m.first] = &m.second;
            out.items.reserve(members.size());
            for (const auto& [name, member] : members)
            {
               out.items.emplace_back(std::string{name}, value{});
               if (!from_json_value(*member, out.items.back().second, depth + 1, why))
                  return false;
            }
         }
         return true;
      }

      // The `variables` object of a GraphQL request, from its JSON text.
      inline std::expected<variables_map, std::string> variables_from_json(std::string_view text)
      {
         variables_map out;
         if (text.empty())
            return out;
         ::psio::json_value doc;
         const auto         status =
            ::psio::decode_json_checked(::psio::json{}, std::span<const char>{text.data(), text.size()}, doc);
         if (!status.ok())
            return std::unexpected(std::string{status.error().what});
         if (doc.is_null())
            return out;
         const auto* members = doc.as_object();
         if (!members)
            return std::unexpected(std::string{"variables must be a JSON object"});
         for (const auto& m : *members)
         {
            value       v;
            std::string why;
            if (!from_json_value(m.second, v, 0, why))
               return std::unexpected(std::move(why));
            out.insert_or_assign(m.first, std::move(v));
         }
         return out;
      }

      // ── Members a type does not have ───────────────────────────────────
      //
      // The name of a member that an input object in `v` has and its type
      // does not, if there is one (the first, in the order the value lists
      // its members). The JSON a value is encoded from is read as any JSON
      // record is — unknown names are skipped — and a request must not carry
      // what the service would not be told of, so the compiler looks first.
      // `variable(name)` is the value of a variable inside `v`, or nullptr.
      // A value that is not of the type's shape is the encoder's to refuse.
      template <typename Value, typename Variable>
      const std::string* unknown_member(const ::psio::Schema& schema, const ::psio::AnyType& type, const Value& given,
                                        const Variable& variable, std::size_t depth = 0)
      {
         namespace st = ::psio::schema_types;
         using kind   = typename Value::kind;
         if (depth > 64)
            return nullptr;
         const Value* v = &given;
         if (v->k == kind::variable)
         {
            v = variable(std::string_view{v->text});
            if (!v)
               return nullptr;
         }
         const ::psio::AnyType* ty = type.resolve(schema);
         if (!ty)
            return nullptr;
         const auto next = [&](const ::psio::schema_types::Box<::psio::AnyType>& inner, const Value& value) -> const std::string* {
            return inner.get() ? unknown_member(schema, *inner, value, variable, depth + 1) : nullptr;
         };
         const auto record = [&](const std::vector<::psio::Member>& members) -> const std::string* {
            for (const auto& [name, value] : v->items)
            {
               const auto at = std::find_if(members.begin(), members.end(),
                                            [&](const ::psio::Member& m) { return m.name == name; });
               if (at == members.end())
                  return &name;
               if (const std::string* inner = next(at->type, value))
                  return inner;
            }
            return nullptr;
         };
         const auto each = [&](const ::psio::schema_types::Box<::psio::AnyType>& element) -> const std::string* {
            for (const auto& item : v->items)
               if (const std::string* inner = next(element, item.second))
                  return inner;
            return nullptr;
         };
         if (const auto* option = std::get_if<st::Option>(&ty->value))
            return next(option->type, *v);
         if (const auto* custom = std::get_if<st::Custom>(&ty->value))
            return custom->id == "box" ? next(custom->type, *v) : nullptr;
         if (v->k == kind::object)
         {
            if (const auto* fields = std::get_if<st::Struct>(&ty->value))
               return record(fields->members);
            if (const auto* fields = std::get_if<st::Object>(&ty->value))
               return record(fields->members);
            return nullptr;
         }
         if (v->k != kind::list)
            return nullptr;
         if (const auto* list = std::get_if<st::List>(&ty->value))
            return each(list->type);
         if (const auto* list = std::get_if<st::BoundedList>(&ty->value))
            return each(list->type);
         if (const auto* array = std::get_if<st::Array>(&ty->value))
            return each(array->type);
         if (const auto* tuple = std::get_if<st::Tuple>(&ty->value))
            for (std::size_t i = 0; i < tuple->members.size() && i < v->items.size(); ++i)
               if (const std::string* inner = next(tuple->members[i], v->items[i].second))
                  return inner;
         return nullptr;
      }

      // ── Wire facts of an argument type ─────────────────────────────────
      //
      // The type as the binary codecs see it: named types followed, and the
      // wrappers that add nothing to the bytes (an Enum, a Custom whose id
      // is a presentation) looked through.
      inline const ::psio::AnyType* wire(const ::psio::Schema& schema, const ::psio::AnyType& type)
      {
         namespace st               = ::psio::schema_types;
         const ::psio::AnyType* out = &type;
         for (std::size_t hops = 0; hops <= 4 * schema.types.size() + 64; ++hops)
         {
            if (const auto* named = std::get_if<st::Enum>(&out->value))
            {
               out = named->type.get();
               if (!out)
                  return nullptr;
               continue;
            }
            if (const auto* custom = std::get_if<st::Custom>(&out->value);
                custom && !::psio::pssz_ir::detail::wire_custom_id(custom->id))
            {
               out = custom->type.get();
               if (!out)
                  return nullptr;
               continue;
            }
            const auto* ref = std::get_if<st::Type>(&out->value);
            if (!ref)
               return out;
            out = schema.get(ref->type);
            if (!out)
               return nullptr;
         }
         return nullptr;
      }

      // What a walk of a type found for the types beneath it, kept for the
      // walk: a schema may refer to one type from many places (a type twelve
      // names deep that names the next four times is sixteen million nodes
      // when every reference is walked), and each is asked about once.
      // `height`: how many nodes deep the walk went beneath the type. A walk
      // refuses a node past kMaxValidationDepth, so what was found for a type
      // near the top is not an answer for the same type met too far down.
      // Only what a walk found is kept: a refusal ends the whole walk.
      template <typename T>
      struct walk_memo
      {
         struct entry
         {
            T           value;
            std::size_t height;
         };
         std::unordered_map<const ::psio::AnyType*, entry> known;
      };

      inline bool fixed_layout_in(const ::psio::Schema& schema, const ::psio::AnyType& input, bool& fixed,
                                  std::size_t depth, walk_memo<bool>& memo, std::size_t& height)
      {
         namespace st = ::psio::schema_types;
         namespace pd = ::psio::pssz_ir::detail;
         fixed        = false;
         height       = 0;
         if (depth > ::psio::kMaxValidationDepth)
            return false;
         const ::psio::AnyType* type = wire(schema, input);
         if (!type)
            return false;
         if (const auto found = memo.known.find(type); found != memo.known.end())
         {
            if (depth + found->second.height > ::psio::kMaxValidationDepth)
               return false;
            fixed  = found->second.value;
            height = found->second.height;
            return true;
         }
         // The node beneath this one, one deeper
         auto beneath = [&](const ::psio::AnyType& child, bool& out)
         {
            std::size_t below = 0;
            if (!fixed_layout_in(schema, child, out, depth + 1, memo, below))
               return false;
            height = std::max(height, below + 1);
            return true;
         };
         auto record = [&](const std::vector<st::Member>& members)
         {
            for (const auto& member : members)
            {
               bool child = false;
               if (!member.type.get() || !beneath(*member.type, child))
                  return false;
               if (!child)
               {
                  fixed = false;
                  return true;
               }
            }
            fixed = true;
            return true;
         };
         bool ok = true;
         if (std::holds_alternative<st::Int>(type->value) || std::holds_alternative<st::Float>(type->value))
            fixed = true;
         else if (const auto* array = std::get_if<st::Array>(&type->value))
            ok = array->type.get() && beneath(*array->type, fixed);
         else if (const auto* fields = std::get_if<st::Struct>(&type->value))
            ok = record(fields->members);
         else if (const auto* object = std::get_if<st::Object>(&type->value))
            ok = pd::dwnc(object->attributes) ? record(object->members) : true;
         else if (const auto* custom = std::get_if<st::Custom>(&type->value))
         {
            if (custom->id == "bool" || custom->id == "char" || custom->id == "bitvector")
               fixed = true;
            else if (pd::byte_adapter_id(custom->id))
               ok = custom->type.get() && beneath(*custom->type, fixed);
         }
         if (ok)
            memo.known[type] = {fixed, height};
         return ok;
      }

      // Whether every value of `type` has one size (then an argument value
      // is in the heap as it is, else after a u16 byte count). The rule of
      // the PSSZ codec's layout (pssz_ir.hpp), for a type whose metadata the
      // codec has accepted. False (the return value): not a usable type.
      inline bool fixed_layout(const ::psio::Schema& schema, const ::psio::AnyType& input, bool& fixed)
      {
         walk_memo<bool> memo;
         std::size_t     height = 0;
         return fixed_layout_in(schema, input, fixed, 0, memo, height);
      }

      // A variable's declared type as text: `[String!]!`. (`nonnull`: bit i
      // says level i is non-null, level 0 the outermost.)
      inline std::string type_text(std::string_view name, unsigned depth, unsigned nonnull)
      {
         std::string out(depth, '[');
         out += name;
         for (unsigned level = depth;; --level)
         {
            if ((nonnull >> level) & 1)
               out.push_back('!');
            if (level == 0)
               break;
            out.push_back(']');
         }
         return out;
      }

      // I-JSON writes an integer beyond 2^53 - 1 as a string; GraphQL has
      // it as a plain integer literal.
      inline bool wide_integer(std::string_view digits) noexcept
      {
         while (!digits.empty() && digits[0] == '-')
            digits.remove_prefix(1);
         if (digits.size() <= 15)
            return false;
         std::uint64_t magnitude = 0;
         const auto    res       = std::from_chars(digits.data(), digits.data() + digits.size(), magnitude);
         return res.ec != std::errc{} || res.ptr != digits.data() + digits.size() ||
                magnitude > (std::uint64_t{1} << 53) - 1;
      }

      // A value as JSON text. A variable has no place in it. nullptr: done.
      inline const char* value_json(const value& v, std::size_t depth, std::string& out)
      {
         if (depth > max_depth_c)
            return "The value is nested too deeply.";
         switch (v.k)
         {
            case value::kind::variable: return "A variable's value cannot hold a variable.";
            case value::kind::integer:
               if (wide_integer(v.text))
                  json_string(v.text, out);
               else
                  out += v.text;
               break;
            case value::kind::floating: out += v.text; break;
            case value::kind::string:
            case value::kind::enumeration: json_string(v.text, out); break;
            case value::kind::boolean: out += v.flag ? "true" : "false"; break;
            case value::kind::null: out += "null"; break;
            case value::kind::list:
            case value::kind::object:
            {
               const bool object = v.k == value::kind::object;
               out.push_back(object ? '{' : '[');
               for (std::size_t i = 0; i < v.items.size(); ++i)
               {
                  if (i)
                     out.push_back(',');
                  if (object)
                  {
                     json_string(v.items[i].first, out);
                     out.push_back(':');
                  }
                  if (const char* why = value_json(v.items[i].second, depth + 1, out))
                     return why;
               }
               out.push_back(object ? '}' : ']');
               break;
            }
         }
         return nullptr;
      }

      // ── The compiler ───────────────────────────────────────────────────
      //
      // A selection set of the document: the selections chained from
      // `first`, or (`single`) that one selection alone.
      struct sel_list
      {
         std::uint32_t first  = nil;
         bool          single = false;
         bool          empty() const noexcept { return first == nil; }
      };

      // One field of a selection set after fragments are expanded and
      // fields with one response key are merged.
      struct collected
      {
         std::string_view      key;
         std::uint32_t         field = nil;
         std::vector<sel_list> sets;
      };
      struct collection
      {
         std::vector<collected>                            items;
         std::unordered_map<std::string_view, std::size_t> index;
      };

      enum class composite : std::uint8_t
      {
         none,
         object,
         union_,
      };
      inline composite composite_of(const field_type& type, std::uint32_t& index)
      {
         const field_type* at = &type;
         while (at)
         {
            if (const auto* object = std::get_if<object_ref>(&at->value))
            {
               index = object->index;
               return composite::object;
            }
            if (const auto* u = std::get_if<union_ref>(&at->value))
            {
               index = u->index;
               return composite::union_;
            }
            if (const auto* option = std::get_if<option_of>(&at->value))
               at = option->type.get();
            else if (const auto* list = std::get_if<list_of>(&at->value))
               at = list->type.get();
            else
               return composite::none;
         }
         return composite::none;
      }

      class compiler
      {
        public:
         const published_schema&                  schema;
         const ast::document&                     doc;
         const ast::operation&                    operation;
         const variables_map&                     variables;
         const std::vector<std::optional<value>>& defaults;  // of the operation's variables, in order
         const ::psio::pssz_ir::CustomHandlers*   handlers;
         locator&                                 where;

         std::vector<std::uint16_t> units{};
         std::vector<char>          heap{};
         std::vector<std::string>   keys{};
         std::vector<std::uint32_t> field_units{};
         std::vector<position>      positions{};
         std::uint64_t              signature = signature_start;
         compile_error              error{};
         std::size_t                work = 0;

         // A parameter, from its first use.
         struct parameter_use
         {
            const argument*              arg = nullptr;
            std::optional<std::uint16_t> fallback;         // the heap offset of its default
            bool                         optional = false;  // every argument it is given to may be null
         };
         // Preparing: a variable `variables` has no value for is a
         // parameter, and its value is each request's.
         bool prepare = false;
         // Preparing: per variable definition, what its uses as a parameter
         // have said of it so far.
         std::vector<std::optional<parameter_use>> uses{};
         // Preparing: the argument units that name a parameter, and the
         // definition each names (numbered once it is known which are used).
         std::vector<std::pair<std::size_t, std::size_t>> parameter_units{};

         bool fail(std::uint32_t pos, std::string message)
         {
            const position p = where.at(pos);
            error            = compile_error{std::move(message), p.line, p.column};
            return false;
         }
         bool spend(std::uint32_t pos)
         {
            return ++work <= max_work || fail(pos, "The query is too large.");
         }

         static std::string quote(std::string_view a) { return "\"" + std::string{a} + "\""; }

         // An integer literal's characters. (The parser stores GraphQL's
         // `-0` as `0`; the source still has it.)
         std::string_view int_text(const in_node& n) const
         {
            const std::string_view text = doc.values.text_of(n);
            if (text == "0" && n.pos + 1 < doc.source.size() && doc.source[n.pos] == '-')
               return "-0";
            return text;
         }

         void to_value(std::uint32_t index, value& out) const
         {
            const in_store& store = doc.values;
            const in_node&  n     = store.nodes[index];
            switch (n.kind)
            {
               case value_kind::variable:
                  out.k    = value::kind::variable;
                  out.text = store.text_of(n);
                  break;
               case value_kind::integer:
                  out.k    = value::kind::integer;
                  out.text = int_text(n);
                  break;
               case value_kind::floating:
                  out.k    = value::kind::floating;
                  out.text = store.text_of(n);
                  break;
               case value_kind::string:
                  out.k    = value::kind::string;
                  out.text = store.text_of(n);
                  break;
               case value_kind::enumeration:
                  out.k    = value::kind::enumeration;
                  out.text = store.text_of(n);
                  break;
               case value_kind::boolean:
                  out.k    = value::kind::boolean;
                  out.flag = n.flag;
                  break;
               case value_kind::list:
               case value_kind::object:
                  out.k = n.kind == value_kind::list ? value::kind::list : value::kind::object;
                  for (std::uint32_t c = n.child; c != nil; c = store.nodes[c].next)
                  {
                     out.items.emplace_back();
                     if (n.kind == value_kind::object)
                        out.items.back().first = store.name_of(store.nodes[c]);
                     to_value(c, out.items.back().second);
                  }
                  break;
               default: out.k = value::kind::null; break;
            }
         }

         // Whether two values of the document are written the same.
         bool same_value(std::uint32_t a, std::uint32_t b) const
         {
            const in_store& store = doc.values;
            const in_node&  x     = store.nodes[a];
            const in_node&  y     = store.nodes[b];
            if (x.kind != y.kind)
               return false;
            switch (x.kind)
            {
               case value_kind::boolean: return x.flag == y.flag;
               case value_kind::integer: return int_text(x) == int_text(y);
               case value_kind::floating:
               case value_kind::string:
               case value_kind::enumeration:
               case value_kind::variable: return store.text_of(x) == store.text_of(y);
               case value_kind::list:
               case value_kind::object:
               {
                  std::uint32_t i = x.child, j = y.child;
                  for (; i != nil && j != nil; i = store.nodes[i].next, j = store.nodes[j].next)
                  {
                     if (x.kind == value_kind::object &&
                         store.name_of(store.nodes[i]) != store.name_of(store.nodes[j]))
                        return false;
                     if (!same_value(i, j))
                        return false;
                  }
                  return i == nil && j == nil;
               }
               default: return true;
            }
         }
         bool same_arguments(std::uint32_t a, std::uint32_t b) const
         {
            for (; a != nil && b != nil; a = doc.arguments[a].next, b = doc.arguments[b].next)
               if (doc.arguments[a].name != doc.arguments[b].name ||
                   !same_value(doc.arguments[a].value, doc.arguments[b].value))
                  return false;
            return a == nil && b == nil;
         }

         // A variable's value: what the request gives, else the
         // definition's default; null (and true): defined, with neither.
         bool variable(std::string_view name, std::uint32_t pos, const value*& out)
         {
            out = nullptr;
            for (std::uint32_t i = 0; i < operation.vars_count; ++i)
            {
               if (doc.variables[operation.vars_first + i].name != name)
                  continue;
               if (const auto given = variables.find(name); given != variables.end())
                  out = &given->second;
               else if (defaults[i])
                  out = &*defaults[i];
               return true;
            }
            return fail(pos, "Variable \"$" + std::string{name} + "\" is not defined.");
         }

         // Preparing: the definition of the variable `name` when it is a
         // parameter (it is defined, and was given no value to compile in).
         std::optional<std::size_t> parameter_of(std::string_view name) const
         {
            if (!prepare || variables.find(name) != variables.end())
               return std::nullopt;
            for (std::uint32_t i = 0; i < operation.vars_count; ++i)
               if (doc.variables[operation.vars_first + i].name == name)
                  return std::size_t{i};
            return std::nullopt;
         }

         // Puts `v`, as the PSSZ of the type of `arg`, in the heap: as it is
         // when the type has a fixed size, else after its byte count.
         bool heap_value(const argument& arg, const value& v, const ast::selection& f, std::size_t& at)
         {
            std::string text;
            if (!json(v, f.pos, 0, text))
               return false;
            // (Every variable in `v` is defined: json() went through them.)
            const auto inner = [&](std::string_view name) -> const value* {
               const value* found = nullptr;
               return variable(name, f.pos, found) ? found : nullptr;
            };
            if (const std::string* name = unknown_member(schema.ir, arg.type, v, inner))
               return fail(f.pos, "Argument " + quote(arg.name) + " of field " + quote(f.name) + " has a member " +
                                     quote(*name) + " that its type does not have.");
            std::vector<char> encoded;
            const auto        status = ::psio::pssz_ir::json_to_pssz(
               schema.ir, arg.type, ::psio::ijson{}, std::span<const char>{text.data(), text.size()},
               encoded, nullptr, ::psio::json_parser::automatic, handlers);
            if (!status.ok())
               return fail(f.pos, "Argument " + quote(arg.name) + " of field " + quote(f.name) +
                                     " has an invalid value: " + text);
            bool fixed = false;
            if (!fixed_layout(schema.ir, arg.type, fixed))
               return fail(f.pos, "pssz schema: the argument type has no layout");
            at = heap.size();
            if (!fixed)
            {
               if (encoded.size() > 0xFFFF)
                  return fail(f.pos, "Argument " + quote(arg.name) + " is too large.");
               heap.push_back(static_cast<char>(encoded.size() & 0xFF));
               heap.push_back(static_cast<char>(encoded.size() >> 8));
            }
            if (at > 0xFFFF || encoded.size() > 0xFFFF || heap.size() + encoded.size() > 0xFFFF)
               return fail(f.pos, "The query's arguments are too large.");
            heap.insert(heap.end(), encoded.begin(), encoded.end());
            return true;
         }

         // The use of parameter `definition` as the argument `arg` (the
         // parameter is numbered when the query is whole). Its first use
         // says what type it has and puts its default in the heap; every
         // other use must be at that type.
         // A variable given to an argument as its whole value: its declared
         // type must be the argument's (the outer `!` aside), and one that
         // may be null needs a default to feed a required argument. This is
         // asked whether the variable's value is compiled in or is each
         // request's, so a text is refused the same way whichever is done
         // with it.
         bool declared(std::size_t definition, const argument& arg, const ast::selection& f)
         {
            const ast::variable& variable = doc.variables[operation.vars_first + definition];
            const bool           required = (variable.type.nonnull & 1) != 0;
            const std::string    declared = type_text(variable.type.name, variable.type.depth,
                                                      static_cast<std::uint8_t>(variable.type.nonnull & ~1u));
            std::string takes = arg.type_name;
            std::erase(takes, ' ');
            const std::string name = "Variable \"$" + std::string{variable.name} + "\"";
            if (declared != takes)
               return fail(f.pos, name + " is declared " + quote(declared) + " and argument " + quote(arg.name) +
                                     " of field " + quote(f.name) + " takes " + quote(arg.type_name) + ".");
            const std::optional<value>& fallback = defaults[definition];
            const bool has_default = fallback && fallback->k != value::kind::null;
            if (!arg.optional && !required && !has_default)
               return fail(f.pos, name + " may be null and argument " + quote(arg.name) + " of field " +
                                     quote(f.name) + " is required: declare it \"" + declared +
                                     "!\" or give it a default.");
            return true;
         }

         bool parameter_unit(std::size_t definition, const argument& arg, const ast::selection& f)
         {
            if (!declared(definition, arg, f))
               return false;
            const ast::variable& variable = doc.variables[operation.vars_first + definition];
            const std::string    name     = "Variable \"$" + std::string{variable.name} + "\"";
            const std::optional<value>& fallback = defaults[definition];
            const bool has_default = fallback && fallback->k != value::kind::null;
            if (std::optional<parameter_use>& first = uses[definition]; first)
            {
               if (!(first->arg->type == arg.type))
                  return fail(f.pos, name + " is given to arguments of different types (" + quote(first->arg->name) +
                                        " and " + quote(arg.name) + "): a parameter has one.");
               first->optional = first->optional && arg.optional;
            }
            else
            {
               parameter_use use{&arg, std::nullopt, arg.optional};
               if (has_default)
               {
                  std::size_t at = 0;
                  if (!heap_value(arg, *fallback, f, at))
                     return false;
                  use.fallback = static_cast<std::uint16_t>(at);
               }
               uses[definition] = use;
            }
            parameter_units.emplace_back(units.size(), definition);
            return true;
         }

         // `v` as JSON text, variables substituted.
         bool json(const value& v, std::uint32_t pos, std::size_t depth, std::string& out)
         {
            if (depth > max_depth_c)
               return fail(pos, "The value is nested too deeply.");
            switch (v.k)
            {
               case value::kind::variable:
               {
                  if (parameter_of(v.text))
                     return fail(pos, "Variable \"$" + v.text +
                                         "\" is inside a list or an input object: a parameter is a whole argument "
                                         "value. Give it a value when the query is prepared, or pass the whole "
                                         "argument as one variable.");
                  const value* inner = nullptr;
                  if (!variable(v.text, pos, inner))
                     return false;
                  if (!inner)
                     out += "null";
                  else if (!json(*inner, pos, depth + 1, out))
                     return false;
                  break;
               }
               case value::kind::integer:
               {
                  // I-JSON writes an integer beyond 2^53 - 1 as a string;
                  // GraphQL has it as a plain integer literal.
                  std::string_view digits = v.text;
                  while (!digits.empty() && digits[0] == '-')
                     digits.remove_prefix(1);
                  bool wide = false;
                  if (digits.size() > 15)
                  {
                     std::uint64_t magnitude = 0;
                     const auto    res       = std::from_chars(digits.data(), digits.data() + digits.size(), magnitude);
                     wide = res.ec != std::errc{} || res.ptr != digits.data() + digits.size() ||
                            magnitude > (std::uint64_t{1} << 53) - 1;
                  }
                  if (wide)
                     json_string(v.text, out);
                  else
                     out += v.text;
                  break;
               }
               case value::kind::floating: out += v.text; break;
               case value::kind::string:
               case value::kind::enumeration: json_string(v.text, out); break;
               case value::kind::boolean: out += v.flag ? "true" : "false"; break;
               case value::kind::null: out += "null"; break;
               case value::kind::list:
                  out.push_back('[');
                  for (std::size_t i = 0; i < v.items.size(); ++i)
                  {
                     if (i)
                        out.push_back(',');
                     if (!json(v.items[i].second, pos, depth + 1, out))
                        return false;
                  }
                  out.push_back(']');
                  break;
               case value::kind::object:
                  out.push_back('{');
                  for (std::size_t i = 0; i < v.items.size(); ++i)
                  {
                     if (i)
                        out.push_back(',');
                     json_string(v.items[i].first, out);
                     out.push_back(':');
                     if (!json(v.items[i].second, pos, depth + 1, out))
                        return false;
                  }
                  out.push_back('}');
                  break;
            }
            return true;
         }

         // Whether `@skip` / `@include` keep a selection.
         bool included(std::uint32_t directives, bool& keep)
         {
            keep = true;
            for (std::uint32_t d = directives; d != nil; d = doc.directives[d].next)
            {
               const ast::directive& directive = doc.directives[d];
               bool                  skip      = false;
               if (directive.name == "skip")
                  skip = true;
               else if (directive.name != "include")
                  return fail(directive.pos, "Unknown directive \"@" + std::string{directive.name} + "\".");
               std::uint32_t condition = nil;
               for (std::uint32_t a = directive.args; a != nil; a = doc.arguments[a].next)
                  if (doc.arguments[a].name == "if")
                  {
                     condition = doc.arguments[a].value;
                     break;
                  }
               if (condition == nil)
                  return fail(directive.pos,
                              "Directive \"@" + std::string{directive.name} + "\" needs the argument \"if\".");
               const in_node& node    = doc.values.nodes[condition];
               bool           boolean = false, flag = false;
               if (node.kind == value_kind::variable)
               {
                  if (parameter_of(doc.values.text_of(node)))
                     return fail(directive.pos,
                                 "Variable \"$" + std::string{doc.values.text_of(node)} +
                                    "\" decides what is selected, and so the type of the answer: it cannot be a "
                                    "parameter. Give it a value when the query is prepared.");
                  const value* given = nullptr;
                  if (!variable(doc.values.text_of(node), directive.pos, given))
                     return false;
                  if (given && given->k == value::kind::boolean)
                  {
                     boolean = true;
                     flag    = given->flag;
                  }
               }
               else if (node.kind == value_kind::boolean)
               {
                  boolean = true;
                  flag    = node.flag;
               }
               if (!boolean)
                  return fail(directive.pos,
                              "Directive \"@" + std::string{directive.name} + "\" needs a Boolean \"if\".");
               if (flag == skip)
               {
                  keep = false;
                  return true;
               }
            }
            return true;
         }

         const ast::fragment* fragment(std::string_view name) const
         {
            for (const auto& f : doc.fragments)
               if (f.name == name)
                  return &f;
            return nullptr;
         }
         static bool spreads(const std::vector<std::string_view>& spreading, std::string_view name)
         {
            return std::find(spreading.begin(), spreading.end(), name) != spreading.end() ||
                   spreading.size() > max_depth_c;
         }
         std::uint32_t next(const sel_list& list, std::uint32_t i) const
         {
            return list.single ? nil : doc.selections[i].next;
         }

         bool collect(const object_type&             object,
                      sel_list                       selections,
                      std::vector<std::string_view>& spreading,
                      collection&                    out)
         {
            for (std::uint32_t i = selections.first; i != nil; i = next(selections, i))
            {
               const ast::selection& s = doc.selections[i];
               if (!spend(s.pos))
                  return false;
               bool keep = true;
               if (!included(s.directives, keep))
                  return false;
               if (!keep)
                  continue;
               switch (s.kind)
               {
                  case ast::selection_kind::field:
                  {
                     const std::string_view key = s.alias.empty() ? s.name : s.alias;
                     if (const auto found = out.index.find(key); found != out.index.end())
                     {
                        collected&            existing = out.items[found->second];
                        const ast::selection& first    = doc.selections[existing.field];
                        if (first.name != s.name || !same_arguments(first.args, s.args))
                           return fail(s.pos, "Fields " + quote(key) +
                                                 " conflict: they select different fields or arguments.");
                        existing.sets.push_back(sel_list{s.set, false});
                     }
                     else
                     {
                        out.index.emplace(key, out.items.size());
                        out.items.push_back(collected{key, i, {sel_list{s.set, false}}});
                     }
                     break;
                  }
                  case ast::selection_kind::spread:
                  {
                     const ast::fragment* f = fragment(s.name);
                     if (!f)
                        return fail(s.pos, "Unknown fragment " + quote(s.name) + ".");
                     if (spreads(spreading, s.name))
                        return fail(s.pos, "Fragment " + quote(s.name) + " spreads itself.");
                     if (f->on != object.name)
                        return fail(s.pos, "Fragment " + quote(s.name) + " is on " + quote(f->on) +
                                              " and cannot be spread on " + quote(object.name) + ".");
                     if (!included(f->directives, keep))
                        return false;
                     if (!keep)
                        continue;
                     spreading.push_back(s.name);
                     if (!collect(object, sel_list{f->set, false}, spreading, out))
                        return false;
                     spreading.pop_back();
                     break;
                  }
                  case ast::selection_kind::inline_fragment:
                     if (!s.name.empty() && s.name != object.name)
                        return fail(s.pos, "A fragment on " + quote(s.name) + " cannot be spread on " +
                                              quote(object.name) + ".");
                     if (!collect(object, sel_list{s.set, false}, spreading, out))
                        return false;
                     break;
               }
            }
            return true;
         }

         // The selections on a union, sorted by the member they apply to:
         // fragments on a member type, fragments on the union itself, and
         // `__typename`, which applies to every member.
         bool union_members(const union_type&                   u,
                            sel_list                            selections,
                            std::vector<std::string_view>&      spreading,
                            std::vector<std::vector<sel_list>>& out)
         {
            for (std::uint32_t i = selections.first; i != nil; i = next(selections, i))
            {
               const ast::selection& s = doc.selections[i];
               if (!spend(s.pos))
                  return false;
               std::string_view condition;       // empty: none
               std::uint32_t    directives = nil;
               sel_list         inner;
               bool             keep = true;
               switch (s.kind)
               {
                  case ast::selection_kind::field:
                     if (s.name != "__typename")
                        return fail(s.pos, "Field " + quote(s.name) + " cannot be selected on the union " +
                                              quote(u.name) + ": select it in a fragment on a member type.");
                     if (!included(s.directives, keep))
                        return false;
                     if (keep)
                        for (auto& list : out)
                           list.push_back(sel_list{i, true});
                     continue;
                  case ast::selection_kind::spread:
                  {
                     const ast::fragment* f = fragment(s.name);
                     if (!f)
                        return fail(s.pos, "Unknown fragment " + quote(s.name) + ".");
                     if (spreads(spreading, s.name))
                        return fail(s.pos, "Fragment " + quote(s.name) + " spreads itself.");
                     if (!included(s.directives, keep))
                        return false;
                     if (keep && !included(f->directives, keep))
                        return false;
                     if (!keep)
                        continue;
                     if (f->on == u.name)
                     {
                        spreading.push_back(s.name);
                        if (!union_members(u, sel_list{f->set, false}, spreading, out))
                           return false;
                        spreading.pop_back();
                        continue;
                     }
                     condition = f->on;
                     inner     = sel_list{f->set, false};
                     break;
                  }
                  case ast::selection_kind::inline_fragment:
                     condition  = s.name;
                     directives = s.directives;
                     inner      = sel_list{s.set, false};
                     break;
               }
               if (!included(directives, keep))
                  return false;
               if (!keep)
                  continue;
               if (condition.empty() || condition == u.name)
               {
                  if (!union_members(u, inner, spreading, out))
                     return false;
                  continue;
               }
               std::size_t member = u.members.size();
               for (std::size_t m = 0; m < u.members.size(); ++m)
                  if (u.members[m] < schema.objects.size() && schema.objects[u.members[m]].name == condition)
                  {
                     member = m;
                     break;
                  }
               if (member == u.members.size())
                  return fail(s.pos, quote(condition) + " is not a member of the union " + quote(u.name) + ".");
               out[member].push_back(inner);
            }
            return true;
         }

         bool unions(std::uint32_t union_index, const std::vector<sel_list>& sets, std::uint32_t pos,
                     std::size_t depth)
         {
            if (depth > max_depth_c)
               return fail(pos, "Selection sets are nested too deeply.");
            if (union_index >= schema.unions.size())
               return fail(pos, "The schema is malformed: no such union type.");
            const union_type& u = schema.unions[union_index];
            if (u.members.size() > 0x1000)
               return fail(pos, "The schema is malformed: a union has too many members.");
            std::vector<std::vector<sel_list>> members(u.members.size());
            for (const sel_list& selections : sets)
            {
               std::vector<std::string_view> spreading;
               if (!union_members(u, selections, spreading, members))
                  return false;
            }
            if (std::all_of(members.begin(), members.end(), [](const auto& m) { return m.empty(); }))
               return fail(pos, "Nothing is selected on " + quote(u.name) + ".");
            for (std::size_t index = 0; index < members.size(); ++index)
            {
               if (members[index].empty())
                  continue;
               signature = fold(signature, member_signature(index));
               units.push_back(static_cast<std::uint16_t>(ON | index));
               const std::size_t length_at = units.size();
               units.push_back(0);
               if (!set(u.members[index], members[index], pos, depth))
                  return false;
               const std::size_t length = units.size() - length_at - 1;
               if (length > 0xFFFF)
                  return fail(pos, "The query is too large.");
               units[length_at] = static_cast<std::uint16_t>(length);
            }
            return true;
         }

         struct given_arg
         {
            std::size_t  index;
            const value* v;  // null: the argument is null
            // The variable definition whose value each request gives.
            std::optional<std::size_t> parameter{};
         };

         bool set(std::uint32_t object_index, const std::vector<sel_list>& sets, std::uint32_t pos,
                  std::size_t depth)
         {
            if (depth > max_depth_c)
               return fail(pos, "Selection sets are nested too deeply.");
            if (object_index >= schema.objects.size())
               return fail(pos, "The schema is malformed: no such object type.");
            const object_type& object = schema.objects[object_index];
            collection         all;
            for (const sel_list& selections : sets)
            {
               std::vector<std::string_view> spreading;
               if (!collect(object, selections, spreading, all))
                  return false;
            }
            if (all.items.empty())
               return fail(pos, "Nothing is selected on " + quote(object.name) + ".");
            for (const collected& item : all.items)
            {
               const ast::selection& f       = doc.selections[item.field];
               const bool            selects = std::any_of(item.sets.begin(), item.sets.end(),
                                                           [](const sel_list& s) { return !s.empty(); });
               if (units.size() > 0xFFFF)
                  return fail(f.pos, "The query is too large.");
               if (f.name == "__typename")
               {
                  if (f.args != nil || selects)
                     return fail(f.pos, "\"__typename\" takes no arguments and has no subfields.");
                  signature = fold(signature, typename_signature);
                  field_units.push_back(static_cast<std::uint32_t>(units.size()));
                  positions.push_back(where.at(f.pos));
                  units.push_back(TYPENAME);
                  keys.emplace_back(item.key);
                  continue;
               }
               if (f.name.starts_with("__"))
                  return fail(f.pos, quote(f.name) +
                                        " is answered from the schema, not by the service (see introspection).");
               const field* described = nullptr;
               std::size_t  slot      = 0;
               for (; slot < object.slots.size(); ++slot)
                  if (object.slots[slot] && object.slots[slot]->name == f.name)
                  {
                     described = &*object.slots[slot];
                     break;
                  }
               if (!described)
                  return fail(f.pos, "Cannot query field " + quote(f.name) + " on type " + quote(object.name) + ".");
               if (slot >= TYPENAME)
                  return fail(f.pos, "The schema is malformed: a type has too many fields.");
               std::uint32_t   child_index = 0;
               const composite child       = composite_of(described->type, child_index);
               if (child != composite::none && !selects)
                  return fail(f.pos, "Field " + quote(f.name) + " needs a selection of subfields.");
               if (child == composite::none && selects)
                  return fail(f.pos, "Field " + quote(f.name) + " has no subfields to select.");

               // The arguments that are given, by parameter index.
               std::size_t written = 0;
               for (std::uint32_t a = f.args; a != nil; a = doc.arguments[a].next)
                  ++written;
               std::vector<value> owned(written);
               std::vector<given_arg> given;
               std::size_t            n = 0;
               for (std::uint32_t a = f.args; a != nil; a = doc.arguments[a].next, ++n)
               {
                  const ast::argument& argument = doc.arguments[a];
                  std::size_t          index    = 0;
                  for (; index < described->args.size(); ++index)
                     if (described->args[index].name == argument.name)
                        break;
                  if (index == described->args.size())
                     return fail(f.pos, "Unknown argument " + quote(argument.name) + " on field " +
                                           quote(f.name) + ".");
                  if (index >= 32)
                     return fail(f.pos, "The schema is malformed: a field has too many arguments.");
                  if (std::any_of(given.begin(), given.end(), [&](const given_arg& g) { return g.index == index; }))
                     return fail(f.pos, "Argument " + quote(argument.name) + " is given twice.");
                  to_value(argument.value, owned[n]);
                  const value* v = &owned[n];
                  if (v->k == value::kind::variable)
                     if (const auto definition = parameter_of(v->text))
                     {
                        given.push_back(given_arg{index, nullptr, definition});
                        continue;
                     }
                  if (v->k == value::kind::variable)
                  {
                     const std::string name = v->text;
                     if (!variable(name, f.pos, v))
                        return false;
                     // Its value is compiled in; its declaration is held
                     // to what a parameter's is.
                     for (std::uint32_t i = 0; i < operation.vars_count; ++i)
                        if (doc.variables[operation.vars_first + i].name == name)
                        {
                           if (!declared(i, described->args[index], f))
                              return false;
                           break;
                        }
                  }
                  if (!v)
                     continue;  // a variable with no value: the argument is not given
                  given.push_back(given_arg{index, v->k == value::kind::null ? nullptr : v});
               }
               for (std::size_t index = 0; index < described->args.size(); ++index)
               {
                  const argument& arg = described->args[index];
                  if (arg.optional)
                     continue;
                  const auto at = std::find_if(given.begin(), given.end(),
                                               [&](const given_arg& g) { return g.index == index; });
                  // (Whether a parameter may feed a required argument is
                  // asked where its unit is written.)
                  if (at == given.end() || (!at->v && !at->parameter))
                     return fail(f.pos, "Argument " + quote(arg.name) + " of field " + quote(f.name) +
                                           " is required.");
               }
               std::stable_sort(given.begin(), given.end(),
                                [](const given_arg& a, const given_arg& b) { return a.index < b.index; });

               signature = fold(signature, described->signature);
               field_units.push_back(static_cast<std::uint32_t>(units.size()));
               positions.push_back(where.at(f.pos));
               units.push_back(static_cast<std::uint16_t>(slot | (child != composite::none ? SET : 0) |
                                                          (given.empty() ? 0 : ARGS)));
               keys.emplace_back(item.key);
               const std::size_t length_at = units.size();
               if (child != composite::none)
                  units.push_back(0);
               for (std::size_t g = 0; g < given.size(); ++g)
               {
                  const std::uint16_t head =
                     static_cast<std::uint16_t>((g + 1 == given.size() ? 0x8000 : 0) | (given[g].index << 10));
                  const argument& arg = described->args[given[g].index];
                  const value*    v   = given[g].v;
                  if (given[g].parameter)
                  {
                     if (!parameter_unit(*given[g].parameter, arg, f))
                        return false;
                     units.push_back(static_cast<std::uint16_t>(head | (PARAMETER << 8)));
                     continue;
                  }
                  if (!v)
                  {
                     units.push_back(static_cast<std::uint16_t>(head | (2 << 8)));
                     continue;
                  }
                  // A small non-negative integer for an integer type: in the unit.
                  const ::psio::AnyType* wire_type = wire(schema.ir, arg.type);
                  if (!wire_type)
                     return fail(f.pos, "pssz schema: unresolved named type");
                  if (const auto* integer = std::get_if<::psio::schema_types::Int>(&wire_type->value);
                      integer && v->k == value::kind::integer && integer->bits >= 8 && integer->bits <= 64)
                  {
                     const std::string_view text = v->text;
                     unsigned               small = 0;
                     const auto res = std::from_chars(text.data(), text.data() + text.size(), small);
                     if (!text.empty() && text[0] != '-' && res.ec == std::errc{} &&
                         res.ptr == text.data() + text.size() &&
                         small <= (integer->isSigned && integer->bits == 8 ? 127u : 255u))
                     {
                        units.push_back(static_cast<std::uint16_t>(head | small));
                        continue;
                     }
                  }
                  std::size_t at = 0;
                  if (!heap_value(arg, *v, f, at))
                     return false;
                  units.push_back(static_cast<std::uint16_t>(head | (1 << 8)));
                  units.push_back(static_cast<std::uint16_t>(at));
               }
               if (child != composite::none)
               {
                  const std::size_t start = units.size();
                  if (!(child == composite::object ? set(child_index, item.sets, f.pos, depth + 1)
                                                   : unions(child_index, item.sets, f.pos, depth + 1)))
                     return false;
                  if (units.size() - start > 0xFFFF)
                     return fail(f.pos, "The query is too large.");
                  units[length_at] = static_cast<std::uint16_t>(units.size() - start);
               }
            }
            return true;
         }
      };

      // ── The type of a response ─────────────────────────────────────────
      class response_walk
      {
         const published_schema&         schema_;
         std::span<const char>           units_;
         const std::vector<std::string>& keys_;
         std::size_t                     key_ = 0;

         bool fail(const char* why)
         {
            if (!error)
               error = why;
            return false;
         }
         bool unit(std::size_t at, std::uint16_t& out)
         {
            if (at >= units_.size() / 2)
               return fail(malformed);
            out = static_cast<std::uint16_t>(static_cast<unsigned char>(units_[2 * at]) |
                                             (static_cast<unsigned char>(units_[2 * at + 1]) << 8));
            return true;
         }
         bool next_key(std::string& out)
         {
            if (key_ >= keys_.size())
               return fail("fewer keys than fields");
            out = keys_[key_++];
            return true;
         }

         bool type(const field_type& t, std::size_t begin, std::size_t end, std::size_t depth, std::size_t nesting,
                   ::psio::AnyType& out)
         {
            namespace st = ::psio::schema_types;
            if (nesting > ::psio::kMaxValidationDepth)
               return fail(malformed);
            if (const auto* leaf = std::get_if<leaf_type>(&t.value))
            {
               out = leaf->wire;
               return true;
            }
            if (const auto* object = std::get_if<object_ref>(&t.value))
               return set(object->index, begin, end, depth + 1, out);
            if (const auto* ref = std::get_if<union_ref>(&t.value))
            {
               // One alternative per member type, written bare: the member
               // under its own selection, or an empty record.
               if (ref->index >= schema_.unions.size())
                  return fail(malformed);
               const union_type&       u = schema_.unions[ref->index];
               std::vector<st::Member> members;
               std::size_t             at = begin;
               for (std::size_t member = 0; member < u.members.size(); ++member)
               {
                  if (u.members[member] >= schema_.objects.size())
                     return fail(malformed);
                  std::uint16_t head     = 0;
                  bool          selected = false;
                  if (at < end)
                  {
                     if (!unit(at, head))
                        return false;
                     selected = static_cast<std::size_t>(head & 0x0FFF) == member;
                  }
                  ::psio::AnyType alternative{st::Object{}};
                  if (selected)
                  {
                     if ((head & 0xF000) != ON)
                        return fail(malformed);
                     std::uint16_t length = 0;
                     if (!unit(at + 1, length))
                        return false;
                     at += 2 + std::size_t{length};
                     if (at > end)
                        return fail(malformed);
                     if (!set(u.members[member], at - length, at, depth + 1, alternative))
                        return false;
                  }
                  members.push_back(st::Member{schema_.objects[u.members[member]].name,
                                               st::Box<::psio::AnyType>{std::move(alternative)},
                                               {}});
               }
               if (at != end)
                  return fail(malformed);
               out = ::psio::AnyType{st::Variant{std::move(members), {st::Attribute{"untagged", std::nullopt}}}};
               return true;
            }
            const field_type* inner_type = nullptr;
            const bool        optional   = std::holds_alternative<option_of>(t.value);
            if (const auto* option = std::get_if<option_of>(&t.value))
               inner_type = option->type.get();
            else if (const auto* list = std::get_if<list_of>(&t.value))
               inner_type = list->type.get();
            if (!inner_type)
               return fail(malformed);
            ::psio::AnyType inner;
            if (!type(*inner_type, begin, end, depth, nesting + 1, inner))
               return false;
            if (optional)
               out = ::psio::AnyType{st::Option{st::Box<::psio::AnyType>{std::move(inner)}}};
            else
               out = ::psio::AnyType{st::List{st::Box<::psio::AnyType>{std::move(inner)}}};
            return true;
         }

        public:
         static constexpr const char* malformed = "malformed pql";
         const char*                  error     = nullptr;

         response_walk(const published_schema& schema, std::span<const char> units,
                       const std::vector<std::string>& keys)
             : schema_(schema), units_(units), keys_(keys)
         {
         }

         bool set(std::uint32_t object_index, std::size_t begin, std::size_t end, std::size_t depth,
                  ::psio::AnyType& out)
         {
            namespace st = ::psio::schema_types;
            if (depth > max_depth_c + 1)
               return fail(malformed);
            if (object_index >= schema_.objects.size())
               return fail(malformed);
            const object_type&      object = schema_.objects[object_index];
            std::vector<st::Member> members;
            std::size_t             at = begin;
            while (at < end)
            {
               std::uint16_t head = 0;
               if (!unit(at, head))
                  return false;
               ++at;
               if ((head & 0x0FFF) == TYPENAME)
               {
                  std::string name;
                  if (!next_key(name))
                     return false;
                  members.push_back(st::Member{std::move(name), st::Box<::psio::AnyType>{schema_.string}, {}});
                  continue;
               }
               const std::size_t slot = head & 0x0FFF;
               if (slot >= object.slots.size() || !object.slots[slot])
                  return fail(malformed);
               const field& f      = *object.slots[slot];
               std::size_t  length = 0;
               if (head & SET)
               {
                  std::uint16_t count = 0;
                  if (!unit(at, count))
                     return false;
                  ++at;
                  length = count;
               }
               if (head & ARGS)
               {
                  for (;;)
                  {
                     std::uint16_t arg = 0;
                     if (!unit(at, arg))
                        return false;
                     at += ((arg >> 8) & 3) == 1 ? 2 : 1;
                     if (arg & 0x8000)
                        break;
                  }
               }
               if (at + length > end)
                  return fail(malformed);
               std::string name;
               if (!next_key(name))
                  return false;
               ::psio::AnyType member;
               if (!type(f.type, at, at + length, depth, 0, member))
                  return false;
               at += length;
               members.push_back(st::Member{std::move(name), st::Box<::psio::AnyType>{std::move(member)}, {}});
            }
            out = ::psio::AnyType{st::Object{std::move(members), {}}};
            return true;
         }
      };

#if defined(__cpp_exceptions)
#define PSIO_PQL_CLIENT_TRY try
#define PSIO_PQL_CLIENT_CATCH(...) catch (const std::exception& caught_) { __VA_ARGS__ }
#else
#define PSIO_PQL_CLIENT_TRY
#define PSIO_PQL_CLIENT_CATCH(...)
#endif
   }  // namespace client_detail

   // `{"errors":[{"message":...}]}`: a request that was not run.
   inline std::string request_error(std::string_view message)
   {
      std::string out = "{\"errors\":[{\"message\":";
      client_detail::json_string(message, out);
      out += "}]}";
      return out;
   }

   // The hash of a schema's bytes: how a client tells whether the schema a
   // service publishes is the one it already has. (FNV-1a, folded: an
   // identity check, not a digest.)
   inline std::uint32_t schema_hash(std::span<const char> schema_bytes) noexcept
   {
      std::uint64_t hash = 0xcbf2'9ce4'8422'2325ull;
      for (const char byte : schema_bytes)
         hash = (hash ^ static_cast<unsigned char>(byte)) * 0x0000'0100'0000'01b3ull;
      return static_cast<std::uint32_t>(hash ^ (hash >> 32));
   }

   namespace client_detail
   {
      // Whether every index in `schema` is in range and every count is one
      // a query can address: what Rust's GqlSchema::check refuses, this
      // refuses. A schema that passes can be compiled against and read with
      // without an index being out of range at any use.
      inline bool indices_in_range(const published_schema& schema)
      {
         const std::uint64_t objects = schema.objects.size();
         const std::uint64_t unions  = schema.unions.size();
         if (schema.query >= objects || (schema.mutation && *schema.mutation >= objects))
            return false;
         const auto type_ok = [&](const field_type& outer)
         {
            const field_type* t = &outer;
            for (std::uint32_t depth = 0;; ++depth)
            {
               if (std::holds_alternative<leaf_type>(t->value))
                  return true;
               if (const auto* o = std::get_if<object_ref>(&t->value))
                  return o->index < objects;
               if (const auto* u = std::get_if<union_ref>(&t->value))
                  return u->index < unions;
               if (depth >= 64)
                  return false;
               const auto* option = std::get_if<option_of>(&t->value);
               const auto& inner  = option ? option->type : std::get<list_of>(t->value).type;
               if (!inner.get())
                  return false;
               t = inner.get();
            }
         };
         for (const object_type& object : schema.objects)
         {
            if (object.slots.size() > 0x0FFF)  // a field unit names a slot in 12 bits; 0xFFF is __typename
               return false;
            for (const auto& slot : object.slots)
               if (slot && (slot->args.size() > 32 || !type_ok(slot->type)))
                  return false;
         }
         for (const union_type& u : schema.unions)
         {
            if (u.members.size() > 255)
               return false;
            for (const std::uint32_t member : u.members)
               if (member >= objects)
                  return false;
         }
         return true;
      }
   }  // namespace client_detail

   // A service's schema from the bytes it publishes. The bytes are not
   // trusted: they are validated as a published_schema, and every index in
   // the schema is checked here (as Rust's GqlSchema::from_bytes does), so
   // that no use of a schema that was read meets one out of range.
   inline std::expected<published_schema, std::string> read_schema(std::span<const char> bytes)
   {
      PSIO_PQL_CLIENT_TRY
      {
         if (const auto status = ::psio::validate_strict<published_schema>(::psio::pssz{}, bytes); !status.ok())
            return std::unexpected(std::string{status.error().what});
         auto schema = ::psio::from_pssz<published_schema>(bytes);
         if (!client_detail::indices_in_range(schema))
            return std::unexpected(std::string{"graphql: a schema index is out of range"});
         return schema;
      }
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(std::string{caught_.what()});)
   }

   // The type of the response to `pql`: each selection set a record whose
   // members are `keys`, in order; a union an `untagged` variant of its
   // member types' records.
   inline std::expected<::psio::AnyType, std::string> derive_response(const published_schema&         schema,
                                                                       std::span<const char>           pql,
                                                                       const std::vector<std::string>& keys)
   {
      using client_detail::response_walk;
      if (pql.size() < 8)
         return std::unexpected(std::string{response_walk::malformed});
      const std::size_t count =
         static_cast<unsigned char>(pql[4]) | (std::size_t{static_cast<unsigned char>(pql[5])} << 8);
      if (pql.size() < 8 + 2 * count)
         return std::unexpected(std::string{response_walk::malformed});
      std::uint32_t root = 0;
      if (pql[2] == 0)
         root = schema.query;
      else if (pql[2] == 1 && schema.mutation)
         root = *schema.mutation;
      else
         return std::unexpected(std::string{response_walk::malformed});
      response_walk   walk{schema, pql.subspan(8, 2 * count), keys};
      ::psio::AnyType out;
      if (!walk.set(root, 0, count, 0, out))
         return std::unexpected(std::string{walk.error ? walk.error : response_walk::malformed});
      return out;
   }

   namespace client_detail
   {
      // The parser's own limits are the Rust parser's: 64 deep.
      inline bool parse_document(std::string_view text, ast::document& doc, compile_error& error)
      {
         ::psio::graphql::limits lim;
         lim.max_document_bytes = std::size_t{0x7FFF'FFFF};
         lim.max_tokens         = static_cast<std::size_t>(-1);
         lim.max_depth          = 64;
         lim.max_input_depth    = 64;
         ::psio::graphql::error parse_error;
         if (::psio::graphql::parse(text, lim, doc, parse_error))
            return true;
         error = compile_error{std::move(parse_error.message), parse_error.line, parse_error.column};
         return false;
      }

      // compile() for a document that is already parsed (from `text`).
      inline std::expected<compiled_query, compile_error> compile_parsed(
         const published_schema&                schema,
         const ast::document&                   doc,
         std::string_view                       text,
         const std::optional<std::string>&      operation_name,
         const variables_map&                   variables,
         const ::psio::pssz_ir::CustomHandlers* handlers,
         bool                                   prepare = false)
      {
         namespace cd = client_detail;
         const ast::operation* selected = nullptr;
         if (operation_name)
         {
            for (const auto& o : doc.operations)
               if (!o.name.empty() && o.name == *operation_name)
               {
                  selected = &o;
                  break;
               }
         }
         else if (doc.operations.size() == 1)
            selected = &doc.operations.front();
         if (!selected)
            return std::unexpected(
               compile_error{"The document has no operation to run, or several and no name.", 1, 1});

         cd::locator where{text};
         auto        fail = [&](std::uint32_t pos, std::string message)
         {
            const position p = where.at(pos);
            return std::unexpected(compile_error{std::move(message), p.line, p.column});
         };
         std::uint32_t root = 0;
         char          op   = 0;
         switch (selected->kind)
         {
            case ast::operation_kind::query: root = schema.query; break;
            case ast::operation_kind::mutation:
               if (!schema.mutation)
                  return fail(selected->pos, "This service has no mutations.");
               root = *schema.mutation;
               op   = 1;
               break;
            case ast::operation_kind::subscription:
               return fail(selected->pos, "Subscriptions are not supported.");
         }

         std::vector<std::optional<cd::value>> defaults(selected->vars_count);
         cd::compiler compiler{schema, doc, *selected, variables, defaults, handlers, where};
         compiler.prepare = prepare;
         compiler.uses.resize(selected->vars_count);
         for (std::uint32_t i = 0; i < selected->vars_count; ++i)
         {
            const ast::variable& variable = doc.variables[selected->vars_first + i];
            if (variable.default_value != nil)
            {
               defaults[i].emplace();
               compiler.to_value(variable.default_value, *defaults[i]);
            }
            else if (!prepare && !variables.contains(variable.name) && (variable.type.nonnull & 1))
               return fail(variable.pos, "Variable \"$" + std::string{variable.name} + "\" is required.");
         }

         if (!compiler.set(root, {cd::sel_list{selected->set, false}}, selected->pos, 0))
            return std::unexpected(std::move(compiler.error));
         if (compiler.units.size() > 0xFFFF)
            return fail(selected->pos, "The query is too large.");

         compiled_query out;
         // The parameters: the variables an argument uses, in the order they
         // are defined. Each use is numbered now that this is known.
         std::vector<std::uint16_t> table;
         std::vector<std::uint16_t> numbers(selected->vars_count, 0);
         for (std::uint32_t i = 0; i < selected->vars_count; ++i)
         {
            const auto& used = compiler.uses[i];
            if (!used)
               continue;
            const ast::variable& variable = doc.variables[selected->vars_first + i];
            const bool           required = (variable.type.nonnull & 1) != 0;
            numbers[i]                    = static_cast<std::uint16_t>(out.parameters.size());
            table.push_back(static_cast<std::uint16_t>((required ? PARAM_REQUIRED : 0) |
                                                       (used->fallback ? PARAM_DEFAULT : 0)));
            table.push_back(used->fallback.value_or(0));
            out.parameters.push_back(parameter{std::string{variable.name}, used->arg->type_name, used->arg->type,
                                               required, !required && used->optional, used->fallback.has_value()});
         }
         if (out.parameters.size() > 255)
            return fail(selected->pos, "The query has more parameters than a query can have (255).");
         for (const auto& [unit, definition] : compiler.parameter_units)
            compiler.units[unit] |= numbers[definition];
         out.pql = {'p', 1, op, static_cast<char>(out.parameters.size())};
         const auto u16 = [&](std::size_t v)
         {
            out.pql.push_back(static_cast<char>(v & 0xFF));
            out.pql.push_back(static_cast<char>((v >> 8) & 0xFF));
         };
         u16(compiler.units.size());
         u16(compiler.heap.size());
         for (const std::uint16_t unit : compiler.units)
            u16(unit);
         for (const std::uint16_t unit : table)
            u16(unit);
         out.pql.insert(out.pql.end(), compiler.heap.begin(), compiler.heap.end());
         out.keys = std::move(compiler.keys);
         auto response = derive_response(schema, out.pql, out.keys);
         if (!response)
            return fail(selected->pos, std::move(response.error()));
         out.response  = std::move(*response);
         out.units     = std::move(compiler.field_units);
         out.positions = std::move(compiler.positions);
         out.signature = compiler.signature;
         return out;
      }
   }  // namespace client_detail

   // Compiles `text` against `schema`.
   inline std::expected<compiled_query, compile_error> compile(const published_schema& schema,
                                                               std::string_view        text,
                                                               const compile_options&  options = {})
   {
      namespace cd = client_detail;
      PSIO_PQL_CLIENT_TRY
      {
         auto variables = cd::variables_from_json(options.variables);
         if (!variables)
            return std::unexpected(compile_error{"The variables cannot be read: " + variables.error(), 1, 1});
         ast::document doc;
         compile_error parse_error;
         if (!cd::parse_document(text, doc, parse_error))
            return std::unexpected(std::move(parse_error));
         return cd::compile_parsed(schema, doc, text, options.operation_name, *variables, options.handlers);
      }
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(compile_error{caught_.what(), 1, 1});)
   }

   // Compiles `text` once, for many requests: a variable that
   // `options.variables` (the *bound* variables, usually none) has no value
   // for becomes a parameter (`compiled_query::parameters`), and each
   // request gives its value (request()) without compiling anything. The
   // bound variables are for those that cannot be parameters: those `@skip`
   // / `@include` test, those inside a list or an input object.
   //
   // A parameter is a whole argument value. Its type is that of the
   // argument it is given to, which its declaration must name; given to
   // several, they must have one wire type. A default is compiled into the
   // query. A variable no argument uses is not a parameter. A text without
   // variables prepares to the query compile() makes of it.
   inline std::expected<compiled_query, compile_error> prepare(const published_schema& schema,
                                                               std::string_view        text,
                                                               const compile_options&  options = {})
   {
      namespace cd = client_detail;
      PSIO_PQL_CLIENT_TRY
      {
         auto bound = cd::variables_from_json(options.variables);
         if (!bound)
            return std::unexpected(compile_error{"The variables cannot be read: " + bound.error(), 1, 1});
         ast::document doc;
         compile_error parse_error;
         if (!cd::parse_document(text, doc, parse_error))
            return std::unexpected(std::move(parse_error));
         return cd::compile_parsed(schema, doc, text, options.operation_name, *bound, options.handlers, true);
      }
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(compile_error{caught_.what(), 1, 1});)
   }

   // The parameter values of one request of a prepared query, as the bytes
   // that follow the query in it (docs/pql.md 3.2): for each parameter the
   // value the JSON object `values` has for its name, encoded as the PSSZ
   // of its type. A name that is not there is a parameter not given (its
   // default is used, or the argument is left out); `null` is null. Names
   // the query does not have are ignored.
   inline std::expected<std::vector<char>, std::string> parameter_values(
      const published_schema& schema, const compiled_query& query, std::string_view values,
      const ::psio::pssz_ir::CustomHandlers* handlers = nullptr)
   {
      namespace cd = client_detail;
      PSIO_PQL_CLIENT_TRY
      {
         const auto given = cd::variables_from_json(values);
         if (!given)
            return std::unexpected("The variables cannot be read: " + given.error());
         const char* const too_large = "the parameter values are larger than a request can carry";
         const std::size_t count     = query.parameters.size();
         if (count > 255)
            return std::unexpected(std::string{too_large});
         std::vector<char> out(2 + 2 * count, 0);
         const auto        put = [&](std::size_t at, std::size_t v)
         {
            out[at]     = static_cast<char>(v & 0xFF);
            out[at + 1] = static_cast<char>((v >> 8) & 0xFF);
         };
         put(0, count);
         for (std::size_t i = 0; i < count; ++i)
         {
            const parameter&  p    = query.parameters[i];
            const std::string name = "Variable \"$" + p.name + "\"";
            const auto        at   = given->find(p.name);
            if (at == given->end())
            {
               if (p.required && !p.has_default)
                  return std::unexpected(name + " is required.");
               continue;  // 0: not given
            }
            if (at->second.k == cd::value::kind::null)
            {
               if (!p.nullable)
                  return std::unexpected(name + " cannot be null.");
               put(2 + 2 * i, 1);
               continue;
            }
            std::string text;
            if (const char* why = cd::value_json(at->second, 0, text))
               return std::unexpected(std::string{why});
            if (const std::string* member = cd::unknown_member(
                   schema.ir, p.type, at->second, [](std::string_view) -> const cd::value* { return nullptr; }))
               return std::unexpected(name + " has a member \"" + *member + "\" that its type does not have.");
            std::vector<char> encoded;
            const auto        status = ::psio::pssz_ir::json_to_pssz(
               schema.ir, p.type, ::psio::ijson{}, std::span<const char>{text.data(), text.size()}, encoded,
               nullptr, ::psio::json_parser::automatic, handlers);
            if (!status.ok())
               return std::unexpected(name + " has an invalid value: " + text);
            bool fixed = false;
            if (!cd::fixed_layout(schema.ir, p.type, fixed))
               return std::unexpected(std::string{"pssz schema: the argument type has no layout"});
            if (out.size() > max_value_bytes || encoded.size() > max_value_bytes)
               return std::unexpected(std::string{too_large});
            put(2 + 2 * i, out.size());
            if (!fixed)
            {
               out.push_back(static_cast<char>(encoded.size() & 0xFF));
               out.push_back(static_cast<char>(encoded.size() >> 8));
            }
            out.insert(out.end(), encoded.begin(), encoded.end());
         }
         if (out.size() > max_value_bytes)
            return std::unexpected(std::string{too_large});
         return out;
      }
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(std::string{caught_.what()});)
   }

   // The request body for one call of a prepared query: its signature, the
   // query, and the parameter values (parameter_values()). Nothing is
   // parsed or compiled but the JSON of the values. For a query without
   // parameters this is `query.request()`.
   inline std::expected<std::vector<char>, std::string> request(
      const published_schema& schema, const compiled_query& query, std::string_view values,
      const ::psio::pssz_ir::CustomHandlers* handlers = nullptr)
   {
      if (query.parameters.empty())
         return query.request();
      std::vector<char> out = query.signed_query();
      auto block = parameter_values(schema, query, values, handlers);
      if (!block)
         return std::unexpected(std::move(block.error()));
      out.insert(out.end(), block->begin(), block->end());
      return out;
   }

   // The GraphQL response for what a service answered: `{"data":...}`, with
   // `"errors":[{"message","locations","path"}]` when fields failed, or
   // `{"errors":[{"message"}]}` when the query was refused. An error: the
   // answer is not one a service gives for this query.
   inline std::expected<std::string, std::string> read_answer(const published_schema& schema,
                                                              const compiled_query&   query,
                                                              std::span<const char>   answer,
                                                              const read_options&     options = {})
   {
      namespace cd = client_detail;
      const auto malformed = [] { return std::unexpected(std::string{"the answer is not a pql response"}); };
      PSIO_PQL_CLIENT_TRY
      {
         if (answer.empty())
            return malformed();
         switch (static_cast<unsigned char>(answer[0]))
         {
            case 1:
            {
               const std::string_view why{answer.data() + 1, answer.size() - 1};
               if (!cd::valid_utf8(why))
                  return malformed();
               return request_error(why);
            }
            case 2:
               // Exactly that answer: one byte.
               if (answer.size() != 1)
                  return malformed();
               return request_error(cd::other_definitions);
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
         if (!::psio::validate_strict<std::vector<field_error>>(::psio::pssz{}, rest).ok())
            return malformed();
         const auto errors = ::psio::from_pssz<std::vector<field_error>>(rest);
         for (const field_error& e : errors)
            if (!cd::valid_utf8(e.message))
               return malformed();

         std::string out = "{\"data\":";
         if (data.empty())
            // No data bytes: a field that cannot be null failed with nothing
            // nullable above it, and `data` is null. (A record is never
            // empty: it has its header.)
            out += "null";
         else
         {
            // The bytes straight to text, by the reader kept in the query.
            // Bytes it refuses are read again by the schema-driven codec,
            // whose reading (and whose message) is the one reported.
            auto reader = query.reader.get();
            if (!reader || reader->schema != &schema.ir || reader->handlers != options.handlers ||
                !reader->transcoder.current())
            {
               reader = std::make_shared<const cd::answer_reader>(schema.ir, query.response, options.handlers);
               query.reader.set(reader);
            }
            ::psio::pssz_ir::read_limits  defaults{};
            ::psio::pssz_ir::read_limits* given = options.limits ? options.limits : &defaults;
            // As they were before the answer was read: the second read
            // below exists for its message and must not count twice.
            ::psio::pssz_ir::read_limits before = *given;
            if (!reader->transcoder.transcode(!options.plain, data, out, nullptr, given).ok())
            {
               ::psio::pssz_ir::read_limits& limits = before;
               const auto status =
                  options.plain ? ::psio::pssz_ir::pssz_to_json(schema.ir, query.response, ::psio::json{}, data,
                                                                out, nullptr, options.handlers, nullptr, &limits)
                                : ::psio::pssz_ir::pssz_to_json(schema.ir, query.response, ::psio::ijson{}, data,
                                                                out, nullptr, options.handlers, nullptr, &limits);
               if (!status.ok())
                  return std::unexpected(std::string{status.error().what});
            }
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
               const field_error& e = errors[i];
               if (i)
                  out.push_back(',');
               out += "{\"message\":";
               cd::json_string(e.message, out);
               // Where the failed field is in the query text.
               for (auto seg = e.path.rbegin(); seg != e.path.rend(); ++seg)
               {
                  if (*seg & INDEX)
                     continue;
                  if (const auto at = field_at(*seg); at && *at < query.positions.size())
                  {
                     const position p = query.positions[*at];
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
                  if (seg & INDEX)
                     out += std::to_string(seg & ~INDEX);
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
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(std::string{caught_.what()});)
   }

   // ── Introspection ─────────────────────────────────────────────────────
   //
   // `__schema` and `__type`, answered by the client: a service executes pql
   // and knows no names; the client holds its published schema. As in the
   // Rust client (rust/psio/src/graphql/introspection.rs), the query is
   // compiled by compile() against the schema of the introspection types
   // (`__Schema`, `__Type`, `__Field`, `__InputValue`, `__EnumValue`,
   // `__Directive`, under a stand-in root), so fragments, aliases,
   // directives, variables and every error are the compiler's; the compiled
   // units are then answered here, straight from the published schema.
   // Nothing is built that is not selected: a `__Type` is a reference, and
   // how deep the answer goes is how deep the query goes (32 selection sets).
   namespace client_detail
   {
      // The stand-in root field a root introspection field is compiled as.
      inline std::string_view root_field(std::string_view name) noexcept
      {
         return name == "__schema" ? "schema_" : name == "__type" ? "type_" : name == "__typename" ? "typename_" : "";
      }

      // The object types of the introspection schema, by index.
      enum meta_object : std::uint32_t
      {
         meta_root,
         meta_schema_type,
         meta_type,
         meta_field,
         meta_input_value,
         meta_enum_value,
         meta_directive,
      };

      // The schema of the introspection types: the same for every service.
      inline const published_schema& meta_schema()
      {
         static const published_schema schema = []
         {
            namespace st = ::psio::schema_types;
            const ::psio::AnyType string{
               st::Custom{st::Box<::psio::AnyType>{::psio::AnyType{
                             st::List{st::Box<::psio::AnyType>{::psio::AnyType{st::Int{8, false}}}}}},
                          "utf8"}};
            const ::psio::AnyType boolean{
               st::Custom{st::Box<::psio::AnyType>{::psio::AnyType{st::Int{1, false}}}, "bool"}};
            auto leaf    = [&](const char* name) { return field_type{leaf_type{name, string}}; };
            auto object  = [](meta_object index) { return field_type{object_ref{index}}; };
            auto option  = [](field_type t) { return field_type{option_of{{std::move(t)}}}; };
            auto list    = [](field_type t) { return field_type{list_of{{std::move(t)}}}; };
            auto plain   = [](const char* name, field_type t) { return field{name, std::move(t), {}, 0}; };
            auto with_deprecated = [&](const char* name, field_type t)
            { return field{name, std::move(t), {argument{"includeDeprecated", boolean, "Boolean", true}}, 0}; };
            auto type = [](const char* name, std::vector<field> fields)
            {
               object_type out;
               out.name = name;
               for (auto& f : fields)
                  out.slots.emplace_back(std::move(f));
               return out;
            };
            published_schema out;
            out.string = string;
            out.query  = meta_root;
            out.objects.push_back(type(
               "Query", {plain("schema_", object(meta_schema_type)),
                         field{"type_", option(object(meta_type)), {argument{"name", string, "String", false}}, 0},
                         plain("typename_", leaf("String"))}));
            out.objects.push_back(type(
               "__Schema", {plain("description", option(leaf("String"))),
                            plain("types", list(object(meta_type))),
                            plain("queryType", object(meta_type)),
                            plain("mutationType", option(object(meta_type))),
                            plain("subscriptionType", option(object(meta_type))),
                            plain("directives", list(object(meta_directive)))}));
            out.objects.push_back(type(
               "__Type", {plain("kind", leaf("String")),
                          plain("name", option(leaf("String"))),
                          plain("description", option(leaf("String"))),
                          plain("specifiedByURL", option(leaf("String"))),
                          with_deprecated("fields", option(list(object(meta_field)))),
                          plain("interfaces", option(list(object(meta_type)))),
                          plain("possibleTypes", option(list(object(meta_type)))),
                          with_deprecated("enumValues", option(list(object(meta_enum_value)))),
                          with_deprecated("inputFields", option(list(object(meta_input_value)))),
                          plain("ofType", option(object(meta_type)))}));
            out.objects.push_back(type(
               "__Field", {plain("name", leaf("String")),
                           plain("description", option(leaf("String"))),
                           with_deprecated("args", list(object(meta_input_value))),
                           plain("type", object(meta_type)),
                           plain("isDeprecated", leaf("Boolean")),
                           plain("deprecationReason", option(leaf("String")))}));
            out.objects.push_back(type(
               "__InputValue", {plain("name", leaf("String")),
                                plain("description", option(leaf("String"))),
                                plain("type", object(meta_type)),
                                plain("defaultValue", option(leaf("String"))),
                                plain("isDeprecated", leaf("Boolean")),
                                plain("deprecationReason", option(leaf("String")))}));
            out.objects.push_back(type(
               "__EnumValue", {plain("name", leaf("String")),
                               plain("description", option(leaf("String"))),
                               plain("isDeprecated", leaf("Boolean")),
                               plain("deprecationReason", option(leaf("String")))}));
            out.objects.push_back(type(
               "__Directive", {plain("name", leaf("String")),
                               plain("description", option(leaf("String"))),
                               plain("locations", list(leaf("String"))),
                               plain("isRepeatable", leaf("Boolean")),
                               with_deprecated("args", list(object(meta_input_value)))}));
            return out;
         }();
         return schema;
      }

      inline constexpr std::string_view built_in_scalars[] = {"Int", "Float", "String", "Boolean", "ID"};
      inline constexpr std::string_view invalid_type        = "__Invalid";

      inline std::string_view object_name(const published_schema& schema, std::uint32_t index) noexcept
      {
         return index < schema.objects.size() ? std::string_view{schema.objects[index].name} : invalid_type;
      }
      inline std::string_view union_name(const published_schema& schema, std::uint32_t index) noexcept
      {
         return index < schema.unions.size() ? std::string_view{schema.unions[index].name} : invalid_type;
      }
      inline std::string_view trim(std::string_view text, bool brackets) noexcept
      {
         auto drop = [&](char c)
         {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' ||
                   (brackets && (c == '[' || c == ']' || c == '!'));
         };
         while (!text.empty() && drop(text.front()))
            text.remove_prefix(1);
         while (!text.empty() && drop(text.back()))
            text.remove_suffix(1);
         return text;
      }

      // Every scalar of the schema: GraphQL's own, then the service's (the
      // distinct leaf names of its fields and arguments, in the order they
      // first appear).
      inline std::vector<std::string_view> scalars(const published_schema& schema)
      {
         std::vector<std::string_view> names(std::begin(built_in_scalars), std::end(built_in_scalars));
         auto add = [&](std::string_view name)
         {
            if (name.empty() || std::find(names.begin(), names.end(), name) != names.end())
               return;
            for (const auto& object : schema.objects)
               if (object.name == name)
                  return;
            for (const auto& u : schema.unions)
               if (u.name == name)
                  return;
            names.push_back(name);
         };
         for (const auto& object : schema.objects)
            for (const auto& slot : object.slots)
            {
               if (!slot)
                  continue;
               const field_type* at = &slot->type;
               while (at)
               {
                  if (const auto* option = std::get_if<option_of>(&at->value))
                     at = option->type.get();
                  else if (const auto* list = std::get_if<list_of>(&at->value))
                     at = list->type.get();
                  else
                     break;
               }
               if (at)
                  if (const auto* leaf = std::get_if<leaf_type>(&at->value))
                     add(leaf->name);
               for (const auto& arg : slot->args)
                  add(trim(arg.type_name, true));
            }
         return names;
      }

      // `__Type`: a reference to a type of the service's schema.
      struct type_ref
      {
         enum class wrap : std::uint8_t
         {
            non_null,
            list,
         };
         enum class named_kind : std::uint8_t
         {
            scalar,
            object,
            union_,
         };
         std::vector<wrap> wrappers{};  // around the named type, outermost first
         std::size_t       skip = 0;    // how many of them were already unwrapped (ofType)
         named_kind        kind = named_kind::scalar;
         std::uint32_t     index = 0;
         std::string_view  scalar{};

         bool bare() const noexcept { return skip >= wrappers.size(); }

         static type_ref named(named_kind kind, std::uint32_t index, std::string_view scalar = {})
         {
            type_ref out;
            out.kind   = kind;
            out.index  = index;
            out.scalar = scalar;
            return out;
         }
         // The type of a field: non-null unless it is an option, and the
         // same for the elements of a list.
         static type_ref of_field(const field_type& type)
         {
            type_ref          out;
            bool              nullable = false;
            const field_type* at       = &type;
            while (at)
            {
               if (const auto* option = std::get_if<option_of>(&at->value))
               {
                  nullable = true;
                  at       = option->type.get();
               }
               else if (const auto* list = std::get_if<list_of>(&at->value))
               {
                  if (!nullable)
                     out.wrappers.push_back(wrap::non_null);
                  out.wrappers.push_back(wrap::list);
                  nullable = false;
                  at       = list->type.get();
               }
               else
                  break;
            }
            if (at)
            {
               if (const auto* leaf = std::get_if<leaf_type>(&at->value))
                  out.scalar = leaf->name;
               else if (const auto* object = std::get_if<object_ref>(&at->value))
               {
                  out.kind  = named_kind::object;
                  out.index = object->index;
               }
               else if (const auto* u = std::get_if<union_ref>(&at->value))
               {
                  out.kind  = named_kind::union_;
                  out.index = u->index;
               }
            }
            if (!nullable)
               out.wrappers.push_back(wrap::non_null);
            return out;
         }
         // The type of an argument: its GraphQL type text (`Int`,
         // `[String!]`) read back, non-null on the outside unless the
         // argument is optional. Text that is not a type is reported as a
         // scalar of that name.
         static type_ref of_argument(const argument& arg)
         {
            const std::string_view text     = trim(arg.type_name, false);
            const bool             required = !arg.optional;
            type_ref               out;
            auto                   parse = [&]() -> bool
            {
               std::size_t lists = 0;
               while (lists < text.size() && text[lists] == '[')
                  ++lists;
               std::size_t at = lists;
               while (at < text.size() && (text[at] == '_' || ::psio::graphql::detail::name_char(text[at])))
                  ++at;
               const std::string_view name = text.substr(lists, at - lists);
               if (name.empty() || lists > 16)
                  return false;
               auto bang = [&]
               {
                  if (at < text.size() && text[at] == '!')
                  {
                     ++at;
                     return true;
                  }
                  return false;
               };
               const bool named_non_null = bang();
               // Whether each list is non-null, innermost first, as the text closes them.
               std::vector<bool> lists_non_null;
               for (std::size_t i = 0; i < lists; ++i)
               {
                  if (at >= text.size() || text[at] != ']')
                     return false;
                  ++at;
                  lists_non_null.push_back(bang());
               }
               if (at != text.size())
                  return false;
               for (std::size_t depth = 0; depth < lists; ++depth)
               {
                  if (lists_non_null[lists - 1 - depth] || (depth == 0 && required))
                     out.wrappers.push_back(wrap::non_null);
                  out.wrappers.push_back(wrap::list);
               }
               if (named_non_null || (lists == 0 && required))
                  out.wrappers.push_back(wrap::non_null);
               out.scalar = name;
               return true;
            };
            if (!parse())
            {
               out.wrappers.clear();
               if (required)
                  out.wrappers.push_back(wrap::non_null);
               out.scalar = text;
            }
            return out;
         }
      };

      // What a selection set of the compiled introspection query is on.
      struct meta_node
      {
         type_ref         type{};             // __Type; the type of an __InputValue
         const field*     described = nullptr;  // __Field
         std::string_view name{};             // __InputValue, __Directive
         std::string_view description{};      // __Directive
      };

      // The response size past which the query is refused.
      inline constexpr std::size_t max_introspection_bytes = std::size_t{16} << 20;

      class introspector
      {
         const published_schema&    schema_;
         const published_schema&    meta_;
         const compiled_query&      query_;
         std::vector<std::uint16_t> units_;
         std::span<const char>      heap_;
         std::vector<std::uint32_t> key_of_;  // by unit index: the index of its key

         bool check() { return ok = ok && out.size() <= max_introspection_bytes; }
         void null() { out += "null"; }
         void string(std::string_view text) { json_string(text, out); }

         template <typename Items, typename Node>
         bool list(meta_object object, const Items& items, Node&& node, std::size_t begin, std::size_t end)
         {
            out.push_back('[');
            bool first = true;
            for (const auto& item : items)
            {
               if (!first)
                  out.push_back(',');
               first = false;
               if (!set(object, node(item), begin, end))
                  return false;
            }
            out.push_back(']');
            return check();
         }
         bool type(const type_ref& t, std::size_t begin, std::size_t end)
         {
            meta_node node;
            node.type = t;
            return set(meta_type, node, begin, end);
         }
         static meta_node input(std::string_view name, type_ref type)
         {
            meta_node node;
            node.name = name;
            node.type = std::move(type);
            return node;
         }

         bool field_value(meta_object object, std::string_view name, const meta_node& node, std::size_t begin,
                          std::size_t end, std::string_view argument)
         {
            using named_kind = type_ref::named_kind;
            switch (object)
            {
               case meta_root:
                  if (name == "schema_")
                     return set(meta_schema_type, meta_node{}, begin, end);
                  if (name == "typename_")
                     return string(object_name(schema_, schema_.query)), true;
                  {
                     // The type named `argument`, if the schema has one.
                     for (std::uint32_t i = 0; i < schema_.objects.size(); ++i)
                        if (schema_.objects[i].name == argument)
                           return type(type_ref::named(named_kind::object, i), begin, end);
                     for (std::uint32_t i = 0; i < schema_.unions.size(); ++i)
                        if (schema_.unions[i].name == argument)
                           return type(type_ref::named(named_kind::union_, i), begin, end);
                     for (const std::string_view scalar : scalars(schema_))
                        if (scalar == argument)
                           return type(type_ref::named(named_kind::scalar, 0, scalar), begin, end);
                     return null(), true;
                  }
               case meta_schema_type:
                  if (name == "types")
                  {
                     // The object types and the unions in schema order, then the scalars.
                     std::vector<type_ref> types;
                     for (std::uint32_t i = 0; i < schema_.objects.size(); ++i)
                        types.push_back(type_ref::named(named_kind::object, i));
                     for (std::uint32_t i = 0; i < schema_.unions.size(); ++i)
                        types.push_back(type_ref::named(named_kind::union_, i));
                     for (const std::string_view scalar : scalars(schema_))
                        types.push_back(type_ref::named(named_kind::scalar, 0, scalar));
                     return list(meta_type, types, [](const type_ref& t) { meta_node n; n.type = t; return n; },
                                 begin, end);
                  }
                  if (name == "queryType")
                     return type(type_ref::named(named_kind::object, schema_.query), begin, end);
                  if (name == "mutationType" && schema_.mutation)
                     return type(type_ref::named(named_kind::object, *schema_.mutation), begin, end);
                  if (name == "directives")
                  {
                     // The directives the compiler knows.
                     const std::pair<std::string_view, std::string_view> directives[] = {
                        {"skip", "Leaves out the field or fragment when `if` is true."},
                        {"include", "Keeps the field or fragment only when `if` is true."}};
                     return list(meta_directive, directives,
                                 [](const auto& d)
                                 {
                                    meta_node n;
                                    n.name        = d.first;
                                    n.description = d.second;
                                    return n;
                                 },
                                 begin, end);
                  }
                  return null(), true;  // description, subscriptionType, no mutationType
               case meta_type:
               {
                  const type_ref& t = node.type;
                  if (name == "kind")
                  {
                     if (!t.bare())
                        string(t.wrappers[t.skip] == type_ref::wrap::non_null ? "NON_NULL" : "LIST");
                     else
                        string(t.kind == named_kind::scalar ? "SCALAR" : t.kind == named_kind::object ? "OBJECT" : "UNION");
                     return true;
                  }
                  if (name == "name" && t.bare())
                  {
                     string(t.kind == named_kind::scalar   ? t.scalar
                            : t.kind == named_kind::object ? object_name(schema_, t.index)
                                                           : union_name(schema_, t.index));
                     return true;
                  }
                  if (name == "fields" && t.bare() && t.kind == named_kind::object && t.index < schema_.objects.size())
                  {
                     // In slot order; hidden slots are not fields.
                     std::vector<const field*> fields;
                     for (const auto& slot : schema_.objects[t.index].slots)
                        if (slot)
                           fields.push_back(&*slot);
                     return list(meta_field, fields, [](const field* f) { meta_node n; n.described = f; return n; },
                                 begin, end);
                  }
                  if (name == "interfaces" && t.bare() && t.kind == named_kind::object)
                     return out += "[]", true;
                  if (name == "possibleTypes" && t.bare() && t.kind == named_kind::union_ &&
                      t.index < schema_.unions.size())
                     return list(meta_type, schema_.unions[t.index].members,
                                 [](std::uint32_t member)
                                 {
                                    meta_node n;
                                    n.type = type_ref::named(named_kind::object, member);
                                    return n;
                                 },
                                 begin, end);
                  if (name == "ofType" && !t.bare())
                  {
                     meta_node inner;
                     inner.type = t;
                     ++inner.type.skip;
                     return set(meta_type, inner, begin, end);
                  }
                  return null(), true;
               }
               case meta_field:
                  if (!node.described)
                     return null(), true;
                  if (name == "name")
                     return string(node.described->name), true;
                  if (name == "args")
                     return list(meta_input_value, node.described->args,
                                 [](const struct argument& a) { return input(a.name, type_ref::of_argument(a)); },
                                 begin, end);
                  if (name == "type")
                     return type(type_ref::of_field(node.described->type), begin, end);
                  if (name == "isDeprecated")
                     return out += "false", true;
                  return null(), true;
               case meta_input_value:
                  if (name == "name")
                     return string(node.name), true;
                  if (name == "type")
                     return type(node.type, begin, end);
                  if (name == "isDeprecated")
                     return out += "false", true;
                  return null(), true;
               case meta_directive:
                  if (name == "name")
                     return string(node.name), true;
                  if (name == "description")
                     return string(node.description), true;
                  if (name == "locations")
                     return out += "[\"FIELD\",\"FRAGMENT_SPREAD\",\"INLINE_FRAGMENT\"]", true;
                  if (name == "isRepeatable")
                     return out += "false", true;
                  {
                     // `@skip` and `@include` each take `if: Boolean!`.
                     type_ref boolean = type_ref::named(named_kind::scalar, 0, "Boolean");
                     boolean.wrappers.push_back(type_ref::wrap::non_null);
                     const meta_node arguments[] = {input("if", std::move(boolean))};
                     return list(meta_input_value, arguments, [](const meta_node& n) { return n; }, begin, end);
                  }
               default: return null(), true;  // __EnumValue: there is never one
            }
         }

        public:
         std::string out{};
         bool        ok = true;

         introspector(const published_schema& schema, const compiled_query& query)
             : schema_(schema), meta_(meta_schema()), query_(query)
         {
            const std::size_t count =
               query.pql.size() >= 8
                  ? static_cast<unsigned char>(query.pql[4]) | (std::size_t{static_cast<unsigned char>(query.pql[5])} << 8)
                  : 0;
            if (query.pql.size() < 8 + 2 * count)
            {
               ok = false;
               return;
            }
            for (std::size_t i = 0; i < count; ++i)
               units_.push_back(static_cast<std::uint16_t>(
                  static_cast<unsigned char>(query.pql[8 + 2 * i]) |
                  (static_cast<unsigned char>(query.pql[9 + 2 * i]) << 8)));
            heap_ = std::span<const char>{query.pql}.subspan(8 + 2 * count);
            key_of_.assign(count, nil);
            for (std::size_t i = 0; i < query.units.size() && i < query.keys.size(); ++i)
               if (query.units[i] < count)
                  key_of_[query.units[i]] = static_cast<std::uint32_t>(i);
         }

         std::size_t unit_count() const noexcept { return units_.size(); }

         // The selection set `[begin, end)` on `node`, a value of the
         // introspection type `object`.
         bool set(meta_object object, const meta_node& node, std::size_t begin, std::size_t end)
         {
            if (!ok || end > units_.size() || object >= meta_.objects.size())
               return ok = false;
            const object_type& described = meta_.objects[object];
            out.push_back('{');
            std::size_t at = begin;
            while (at < end)
            {
               const std::size_t   unit_at = at;
               const std::uint16_t head    = units_[at++];
               if (key_of_[unit_at] == nil)
                  return ok = false;
               if (unit_at != begin)
                  out.push_back(',');
               string(query_.keys[key_of_[unit_at]]);
               out.push_back(':');
               if ((head & 0x0FFF) == TYPENAME)
               {
                  string(described.name);
                  continue;
               }
               const std::size_t slot = head & 0x0FFF;
               if (slot >= described.slots.size() || !described.slots[slot])
                  return ok = false;
               std::size_t length = 0;
               if (head & SET)
               {
                  if (at >= end)
                     return ok = false;
                  length = units_[at++];
               }
               // The one argument that is read: `name` of `__type`, a
               // string in the heap after its byte count.
               std::string_view argument;
               if (head & ARGS)
                  for (;;)
                  {
                     if (at >= end)
                        return ok = false;
                     const std::uint16_t arg = units_[at++];
                     if (((arg >> 8) & 3) == 1)
                     {
                        if (at >= end)
                           return ok = false;
                        const std::size_t offset = units_[at++];
                        if (object == meta_root)
                        {
                           if (offset + 2 > heap_.size())
                              return ok = false;
                           const std::size_t size = static_cast<unsigned char>(heap_[offset]) |
                                                    (std::size_t{static_cast<unsigned char>(heap_[offset + 1])} << 8);
                           if (offset + 2 + size > heap_.size())
                              return ok = false;
                           argument = std::string_view{heap_.data() + offset + 2, size};
                        }
                     }
                     if (arg & 0x8000)
                        break;
                  }
               if (at + length > end)
                  return ok = false;
               if (!field_value(object, described.slots[slot]->name, node, at, at + length, argument) || !check())
                  return ok = false;
               at += length;
            }
            out.push_back('}');
            return check();
         }
      };

      // Whether every root field under `first` is an introspection field.
      // `found` is set when there is at least one. Bounded: inline
      // fragments nest as deep as the parser lets them, named fragments at
      // most 32 (which also stops a fragment that spreads itself).
      inline bool only_introspection(const ast::document& doc, std::uint32_t first,
                                     std::vector<std::string_view>& spreading, bool& found)
      {
         for (std::uint32_t i = first; i != nil; i = doc.selections[i].next)
         {
            const ast::selection& s = doc.selections[i];
            switch (s.kind)
            {
               case ast::selection_kind::field:
                  found = true;
                  if (root_field(s.name).empty())
                     return false;
                  break;
               case ast::selection_kind::inline_fragment:
                  if (!only_introspection(doc, s.set, spreading, found))
                     return false;
                  break;
               case ast::selection_kind::spread:
               {
                  const ast::fragment* fragment = nullptr;
                  for (const auto& f : doc.fragments)
                     if (f.name == s.name)
                     {
                        fragment = &f;
                        break;
                     }
                  if (!fragment || spreading.size() >= 32 ||
                      std::find(spreading.begin(), spreading.end(), s.name) != spreading.end())
                     return false;
                  spreading.push_back(s.name);
                  const bool only = only_introspection(doc, fragment->set, spreading, found);
                  spreading.pop_back();
                  if (!only)
                     return false;
                  break;
               }
            }
         }
         return true;
      }
      // One operation, a query, whose root fields are all `__schema`,
      // `__type` or `__typename`.
      inline bool document_is_introspection(const ast::document& doc)
      {
         if (doc.operations.size() != 1 || doc.operations[0].kind != ast::operation_kind::query)
            return false;
         bool                          found = false;
         std::vector<std::string_view> spreading;
         return only_introspection(doc, doc.operations[0].set, spreading, found) && found;
      }

      // Renames the root introspection fields to the fields of the stand-in
      // root, keeping each response key: a field with no alias gets its own
      // name as one. Inline fragments at the root are followed; a type
      // condition naming the service's query type becomes the stand-in
      // root's name.
      inline void rewrite_root(ast::document& doc, std::uint32_t first, std::string_view query_type)
      {
         for (std::uint32_t i = first; i != nil; i = doc.selections[i].next)
         {
            ast::selection& s = doc.selections[i];
            if (s.kind == ast::selection_kind::field)
            {
               if (const std::string_view stand_in = root_field(s.name); !stand_in.empty())
               {
                  if (s.alias.empty())
                     s.alias = s.name;
                  s.name = stand_in;
               }
            }
            else if (s.kind == ast::selection_kind::inline_fragment)
            {
               if (!s.name.empty() && s.name == query_type)
                  s.name = "Query";
               rewrite_root(doc, s.set, query_type);
            }
         }
      }

      inline void replace_all(std::string& text, std::string_view from, std::string_view to)
      {
         for (std::size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size())
            text.replace(at, from.size(), to);
      }
   }  // namespace client_detail

   // Whether `text` is an introspection query: a document with one
   // operation, a query, whose root fields (through fragments) are all
   // `__schema`, `__type` or `__typename`. Such a query is answered by
   // introspect(), not sent to the service. False for text that does not
   // parse, and for a query that mixes introspection with the service's own
   // fields (the compiler refuses that one, saying why).
   inline bool is_introspection(std::string_view text)
   {
      PSIO_PQL_CLIENT_TRY
      {
         ast::document doc;
         compile_error error;
         return client_detail::parse_document(text, doc, error) && client_detail::document_is_introspection(doc);
      }
      PSIO_PQL_CLIENT_CATCH((void)caught_; return false;)
   }

   // The GraphQL response to the introspection query `text`, answered from
   // `schema`: `{"data":{...}}`, or `{"errors":[...]}` when the text is not
   // a valid introspection query.
   inline std::string introspect(const published_schema& schema,
                                 std::string_view        text,
                                 std::string_view        variables_json = {})
   {
      namespace cd = client_detail;
      PSIO_PQL_CLIENT_TRY
      {
         ast::document doc;
         compile_error error;
         if (!cd::parse_document(text, doc, error))
            return request_error(error.to_string());
         if (!cd::document_is_introspection(doc))
            return request_error("Not an introspection query: one query that selects only \"__schema\", "
                                 "\"__type\" or \"__typename\".");
         auto variables = cd::variables_from_json(variables_json);
         if (!variables)
            return request_error("The variables cannot be read: " + variables.error());

         // The document as the stand-in root has it. A fragment on the
         // service's query type can only be spread at the root.
         const std::string_view query_type = cd::object_name(schema, schema.query);
         for (const auto& operation : doc.operations)
            cd::rewrite_root(doc, operation.set, query_type);
         for (std::size_t i = 0; i < doc.fragments.size(); ++i)
            if (doc.fragments[i].on == query_type)
            {
               doc.fragments[i].on = "Query";
               cd::rewrite_root(doc, doc.fragments[i].set, query_type);
            }

         const auto query = cd::compile_parsed(cd::meta_schema(), doc, text, std::nullopt, *variables, nullptr);
         if (!query)
         {
            // The stand-in root's field names are an implementation
            // detail: an error names the fields as the query wrote them.
            std::string why = query.error().to_string();
            cd::replace_all(why, "\"schema_\"", "\"__schema\"");
            cd::replace_all(why, "\"type_\"", "\"__type\"");
            cd::replace_all(why, "\"typename_\"", "\"__typename\"");
            return request_error(why);
         }
         cd::introspector walk{schema, *query};
         walk.out = "{\"data\":";
         if (!walk.set(cd::meta_root, cd::meta_node{}, 0, walk.unit_count()))
            return request_error(walk.out.size() > cd::max_introspection_bytes
                                    ? "the response is larger than this service allows"
                                    : "the introspection query cannot be answered");
         walk.out.push_back('}');
         return std::move(walk.out);
      }
      PSIO_PQL_CLIENT_CATCH(return request_error(caught_.what());)
   }

   // ── A schema and a compiled query as text ─────────────────────────────
   namespace client_detail
   {
      // `[_A-Za-z][_0-9A-Za-z]*`
      inline bool is_name(std::string_view text) noexcept
      {
         if (text.empty() || !::psio::graphql::detail::name_start(text[0]))
            return false;
         return std::all_of(text.begin(), text.end(), [](char c) { return ::psio::graphql::detail::name_char(c); });
      }

      inline bool fixed_size_in(const ::psio::Schema& schema, const ::psio::AnyType& input, std::size_t& size,
                                std::size_t depth, walk_memo<std::size_t>& memo, std::size_t& height)
      {
         namespace st = ::psio::schema_types;
         namespace pd = ::psio::pssz_ir::detail;
         size         = 0;
         height       = 0;
         if (depth > ::psio::kMaxValidationDepth)
            return false;
         const ::psio::AnyType* type = wire(schema, input);
         if (!type)
            return false;
         if (const auto found = memo.known.find(type); found != memo.known.end())
         {
            if (depth + found->second.height > ::psio::kMaxValidationDepth)
               return false;
            size   = found->second.value;
            height = found->second.height;
            return true;
         }
         auto beneath = [&](const ::psio::AnyType& child, std::size_t& out)
         {
            std::size_t below = 0;
            if (!fixed_size_in(schema, child, out, depth + 1, memo, below))
               return false;
            height = std::max(height, below + 1);
            return true;
         };
         auto record = [&](const std::vector<st::Member>& members)
         {
            std::size_t total = 0;
            for (const auto& member : members)
            {
               std::size_t child = 0;
               if (!member.type.get() || !beneath(*member.type, child) || child > 0xFFFF - total)
                  return false;
               total += child;
            }
            size = total;
            return true;
         };
         bool ok = false;
         if (const auto* integer = std::get_if<st::Int>(&type->value))
         {
            size = integer->bits / 8;
            ok   = integer->bits >= 8 && integer->bits % 8 == 0;
         }
         else if (const auto* real = std::get_if<st::Float>(&type->value))
         {
            size = real->exp == 8 ? 4 : 8;
            ok   = true;
         }
         else if (const auto* array = std::get_if<st::Array>(&type->value))
         {
            std::size_t element = 0;
            // An argument value is in a heap of at most 64 KiB.
            if (array->type.get() && beneath(*array->type, element) &&
                !(element && array->len > 0xFFFF / element))
            {
               size = element * static_cast<std::size_t>(array->len);
               ok   = true;
            }
         }
         else if (const auto* fields = std::get_if<st::Struct>(&type->value))
            ok = record(fields->members);
         else if (const auto* object = std::get_if<st::Object>(&type->value))
            ok = pd::dwnc(object->attributes) && record(object->members);
         else if (const auto* custom = std::get_if<st::Custom>(&type->value))
         {
            if (custom->id == "bool" || custom->id == "char")
            {
               size = 1;
               ok   = true;
            }
            else if (custom->id == "bitvector")
            {
               const ::psio::AnyType* bits = custom->type.get() ? custom->type->resolve(schema) : nullptr;
               const auto*            array = bits ? std::get_if<st::Array>(&bits->value) : nullptr;
               if (array && array->len <= 8 * 0xFFFFull)
               {
                  size = static_cast<std::size_t>((array->len + 7) / 8);
                  ok   = true;
               }
            }
            else if (pd::byte_adapter_id(custom->id))
               ok = custom->type.get() && beneath(*custom->type, size);
         }
         if (ok)
            memo.known[type] = {size, height};
         return ok;
      }

      // The encoded size of a type fixed_layout() found fixed. False: not
      // a type this client can size.
      inline bool fixed_size(const ::psio::Schema& schema, const ::psio::AnyType& input, std::size_t& size)
      {
         walk_memo<std::size_t> memo;
         std::size_t            height = 0;
         return fixed_size_in(schema, input, size, 0, memo, height);
      }

      // A field's type as GraphQL writes it: non-null unless it is an
      // option, and the same for the elements of a list.
      inline void sdl_type(const published_schema& schema, const field_type& type, std::string& out)
      {
         std::vector<std::string_view> closers;  // of the lists that are open, outermost first
         bool                          nullable = false;
         const field_type*             at       = &type;
         while (at)
         {
            if (const auto* option = std::get_if<option_of>(&at->value))
            {
               nullable = true;
               at       = option->type.get();
               continue;
            }
            if (const auto* list = std::get_if<list_of>(&at->value))
            {
               out.push_back('[');
               closers.push_back(nullable ? "]" : "]!");
               nullable = false;
               at       = list->type.get();
               continue;
            }
            if (const auto* leaf = std::get_if<leaf_type>(&at->value))
               out += leaf->name;
            else if (const auto* object = std::get_if<object_ref>(&at->value))
               out += object_name(schema, object->index);
            else if (const auto* u = std::get_if<union_ref>(&at->value))
               out += union_name(schema, u->index);
            if (!nullable)
               out.push_back('!');
            break;
         }
         for (auto closer = closers.rbegin(); closer != closers.rend(); ++closer)
            out += *closer;
      }

      // The type a value of `type` is written as: through aliases,
      // optionals and boxes, none of which the text shows.
      inline const ::psio::AnyType* written_type(const ::psio::Schema& schema, const ::psio::AnyType* type)
      {
         namespace st = ::psio::schema_types;
         for (int hops = 0; type && hops < 64; ++hops)
         {
            type = type->resolve(schema);
            if (!type)
               return nullptr;
            if (const auto* option = std::get_if<st::Option>(&type->value))
               type = option->type.get();
            else if (const auto* custom = std::get_if<st::Custom>(&type->value); custom && custom->id == "box")
               type = custom->type.get();
            else
               return type;
         }
         return nullptr;
      }

      // The JSON text `json`, a value of `type`, as a GraphQL literal: an
      // object's member names are written bare, and so is the name of an
      // enum's value (`RED`, not `"RED"`: an enum literal is what GraphQL
      // takes for an enum), and an integer that I-JSON writes as a string
      // (one past 2^53) is an integer again. Everything else is as JSON has
      // it. A scan with a stack, not a recursive parser.
      inline bool graphql_value(const ::psio::Schema& schema, const ::psio::AnyType& type, std::string_view json,
                                std::string& out, std::string& why)
      {
         namespace st = ::psio::schema_types;
         // Where the value being written is, in its type.
         struct inside
         {
            bool                                          object = false;
            const std::vector<::psio::Member>*            members = nullptr;  // of a record
            const ::psio::AnyType*                        element = nullptr;  // of a list
            const std::vector<::psio::schema_types::Box<::psio::AnyType>>* tuple = nullptr;
            std::size_t                                   next = 0;           // of a tuple
         };
         std::vector<inside>    stack;
         // The type of the value that comes next.
         const ::psio::AnyType* expect = written_type(schema, &type);
         const auto             element_type = [&]() -> const ::psio::AnyType* {
            if (stack.empty() || stack.back().object)
               return nullptr;
            inside& top = stack.back();
            if (top.tuple)
               return written_type(schema, top.next < top.tuple->size() ? (*top.tuple)[top.next++].get() : nullptr);
            return written_type(schema, top.element);
         };
         bool        key_next = false;
         std::size_t at       = 0;
         while (at < json.size())
         {
            const char byte = json[at];
            switch (byte)
            {
               case '"':
               {
                  const std::size_t start = at++;
                  for (;;)
                  {
                     if (at >= json.size())
                        return why = "an argument value that is not JSON", false;
                     if (json[at] == '\\')
                        at += 2;
                     else if (json[at] == '"')
                        break;
                     else
                        ++at;
                  }
                  ++at;
                  const std::string_view text = json.substr(start, at - start);
                  const std::string_view name = text.substr(1, text.size() - 2);
                  if (key_next)
                  {
                     if (!is_name(name))
                     {
                        why = "an argument has a member named " + std::string{text} + ", which GraphQL cannot write";
                        return false;
                     }
                     out += name;
                     key_next = false;
                     expect   = nullptr;
                     if (!stack.empty() && stack.back().members)
                        for (const auto& member : *stack.back().members)
                           if (member.name == name)
                           {
                              expect = written_type(schema, member.type.get());
                              break;
                           }
                     break;
                  }
                  bool bare = false;
                  if (expect)
                  {
                     if (const auto* named = std::get_if<st::Enum>(&expect->value))
                        bare = is_name(name) && name != "true" && name != "false" && name != "null" &&
                               std::any_of(named->members.begin(), named->members.end(),
                                           [&](const auto& member) { return member.name == name; });
                     else if (std::holds_alternative<st::Int>(expect->value))
                     {
                        // `-?[0-9]+`
                        const std::string_view digits = !name.empty() && name[0] == '-' ? name.substr(1) : name;
                        bare = !digits.empty() &&
                               std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
                     }
                  }
                  out += bare ? name : text;
                  break;
               }
               case '{':
               case '[':
               {
                  inside in;
                  in.object = byte == '{';
                  if (expect && in.object)
                  {
                     if (const auto* fields = std::get_if<st::Struct>(&expect->value))
                        in.members = &fields->members;
                     else if (const auto* fields = std::get_if<st::Object>(&expect->value))
                        in.members = &fields->members;
                  }
                  else if (expect)
                  {
                     if (const auto* list = std::get_if<st::List>(&expect->value))
                        in.element = list->type.get();
                     else if (const auto* list = std::get_if<st::BoundedList>(&expect->value))
                        in.element = list->type.get();
                     else if (const auto* array = std::get_if<st::Array>(&expect->value))
                        in.element = array->type.get();
                     else if (const auto* tuple = std::get_if<st::Tuple>(&expect->value))
                        in.tuple = &tuple->members;
                  }
                  stack.push_back(in);
                  key_next = in.object;
                  expect   = element_type();
                  out.push_back(byte);
                  ++at;
                  break;
               }
               case '}':
               case ']':
                  if (!stack.empty())
                     stack.pop_back();
                  key_next = false;
                  expect   = nullptr;
                  out.push_back(byte);
                  ++at;
                  break;
               case ',':
                  key_next = !stack.empty() && stack.back().object;
                  expect   = element_type();
                  out += ", ";
                  ++at;
                  break;
               case ':':
                  out += ": ";
                  ++at;
                  break;
               default:
               {
                  // A number or a word: up to the next structural character.
                  const std::size_t start = at;
                  while (at < json.size() && std::string_view{"\"{}[],:"}.find(json[at]) == std::string_view::npos)
                     ++at;
                  out += trim(json.substr(start, at - start), false);
               }
            }
         }
         return true;
      }

      class text_writer
      {
         // The deepest nesting of selection sets and type conditions that
         // is followed: the compiler nests 33 deep at most, each possibly
         // under a type condition; garbled pql can claim more.
         static constexpr std::size_t max_nesting = 72;

         const published_schema&                schema_;
         std::span<const char>                  units_;
         std::span<const char>                  heap_;
         const std::vector<std::string>&        keys_;
         const ::psio::pssz_ir::CustomHandlers* handlers_;
         // What reading the argument values may do between them: one budget
         // for the query (pssz_ir::read_limits, the defaults).
         ::psio::pssz_ir::read_limits           limits_{};
         // The parameter table, and per parameter the argument that first
         // uses it: its type is the parameter's.
         std::span<const char>                  parameters_{};
         std::vector<const argument*>           used_{};
         const std::vector<parameter>*          names_ = nullptr;

         bool fail(std::string why)
         {
            error = std::move(why);
            return false;
         }
         // The name of parameter `number`: the one the query was prepared
         // with, or `p<number>` when the names are not known.
         bool parameter_name(std::size_t number)
         {
            if (!names_ || number >= names_->size())
               out += "p" + std::to_string(number);
            else if (!is_name((*names_)[number].name))
            {
               std::string quoted;
               json_string((*names_)[number].name, quoted);
               return fail("the parameter name " + quoted + " is not a GraphQL name");
            }
            else
               out += (*names_)[number].name;
            return true;
         }
         // The unit at `at`, which must be inside the set that ends at `end`.
         bool next(std::size_t& at, std::size_t end, std::uint16_t& unit)
         {
            if (at >= end || 2 * at + 2 > units_.size())
               return fail("malformed pql");
            unit = static_cast<std::uint16_t>(static_cast<unsigned char>(units_[2 * at]) |
                                              (static_cast<unsigned char>(units_[2 * at + 1]) << 8));
            ++at;
            return true;
         }
         void indent(std::size_t depth) { out.append(2 * depth, ' '); }

         // Writes the next response key as an alias, unless it is `name`.
         bool alias(std::string_view name)
         {
            if (key >= keys_.size())
               return fail("fewer keys than fields");
            const std::string& k = keys_[key++];
            if (k != name)
            {
               if (!is_name(k))
               {
                  std::string quoted;
                  json_string(k, quoted);
                  return fail("the response key " + quoted + " is not a GraphQL name");
               }
               out += k;
               out += ": ";
            }
            return true;
         }

         // The selection `[begin, end)` on a union: one
         // `... on Member { ... }` per block.
         bool unions(std::uint32_t union_index, std::size_t begin, std::size_t end, std::size_t depth)
         {
            if (depth > max_nesting)
               return fail("selection sets nested too deeply");
            if (begin >= end)
               return fail("an empty selection set");
            if (union_index >= schema_.unions.size())
               return fail("malformed pql");
            const union_type& u = schema_.unions[union_index];
            out += "{\n";
            std::optional<std::size_t> last;
            std::size_t                at = begin;
            while (at < end)
            {
               std::uint16_t unit = 0;
               if (!next(at, end, unit))
                  return false;
               const std::size_t index = unit & 0x0FFF;
               if ((unit & 0xF000) != ON || (last && index <= *last))
                  return fail("a union needs one type condition per member, in order");
               last = index;
               if (index >= u.members.size())
                  return fail("no such member of the union");
               const std::uint32_t member = u.members[index];
               std::uint16_t       length = 0;
               if (!next(at, end, length))
                  return false;
               if (length > end - at)
                  return fail("a selection set longer than its parent");
               indent(depth + 1);
               out += "... on ";
               if (member >= schema_.objects.size())
                  return fail("malformed pql");
               out += schema_.objects[member].name;
               out.push_back(' ');
               if (!set(member, at, at + length, depth + 1))
                  return false;
               out.push_back('\n');
               at += length;
            }
            indent(depth);
            out.push_back('}');
            return true;
         }

         // The argument units at `at`, as `(name: value, ...)`.
         bool arguments(const field& f, std::size_t& at, std::size_t end)
         {
            std::uint32_t given = 0;
            out.push_back('(');
            for (;;)
            {
               std::uint16_t unit = 0;
               if (!next(at, end, unit))
                  return false;
               const std::uint32_t index = (unit >> 10) & 31;
               if (index >= f.args.size())
                  return fail("no such argument");
               const argument& arg = f.args[index];
               if (given & (std::uint32_t{1} << index))
                  return fail("an argument given twice");
               if (given)
                  out += ", ";
               given |= std::uint32_t{1} << index;
               out += arg.name;
               out += ": ";
               switch ((unit >> 8) & 3)
               {
                  case 0:
                  {
                     // The compiler puts a value in the unit only for an
                     // integer type; for any other the text would not compile.
                     const ::psio::AnyType* wire_type = wire(schema_.ir, arg.type);
                     if (!wire_type)
                        return fail("pssz schema: unresolved named type");
                     const auto* integer = std::get_if<::psio::schema_types::Int>(&wire_type->value);
                     if (!integer || integer->bits < 8 || integer->bits > 64)
                        return fail("an immediate for an argument that is not an integer");
                     out += std::to_string(unit & 0xFF);
                     break;
                  }
                  case 1:
                  {
                     std::uint16_t offset = 0;
                     if (!next(at, end, offset) || !heap_value(arg.type, offset))
                        return false;
                     break;
                  }
                  case 2:
                     if (!arg.optional)
                        return fail("null for an argument that is not optional");
                     out += "null";
                     break;
                  default:
                  {
                     const std::size_t number = unit & 0xFF;
                     if (number >= used_.size())
                        return fail("no such parameter");
                     if (const argument* first = used_[number]; !first)
                        used_[number] = &arg;
                     else if (!(first->type == arg.type) || first->type_name != arg.type_name)
                        return fail("a parameter given to arguments of different types");
                     out.push_back('$');
                     if (!parameter_name(number))
                        return false;
                  }
               }
               if (unit & 0x8000)
                  break;
            }
            for (std::size_t index = 0; index < f.args.size(); ++index)
               if (!f.args[index].optional && (index >= 32 || !(given & (std::uint32_t{1} << index))))
                  return fail("a required argument is missing");
            out.push_back(')');
            return true;
         }

         // The value at `offset` in the heap — the PSSZ of `type`, after a
         // u16 byte count unless the type has a fixed size — as a GraphQL
         // literal.
         bool heap_value(const ::psio::AnyType& type, std::size_t offset)
         {
            const char* const outside = "an argument value outside the heap";
            // The schema's own errors (a type the codec does not have) first.
            if (const auto status = ::psio::pssz_ir::detail::Codec<0>(schema_.ir).metadata(type); !status.ok())
               return fail(std::string{status.error().what});
            bool fixed = false;
            if (!fixed_layout(schema_.ir, type, fixed))
               return fail("pssz schema: the argument type has no layout");
            std::span<const char> bytes;
            if (fixed)
            {
               std::size_t size = 0;
               if (!fixed_size(schema_.ir, type, size))
                  return fail("pssz schema: the argument type has no layout");
               if (offset > heap_.size() || size > heap_.size() - offset)
                  return fail(outside);
               bytes = heap_.subspan(offset, size);
            }
            else
            {
               if (offset + 2 > heap_.size())
                  return fail(outside);
               const std::size_t count = static_cast<unsigned char>(heap_[offset]) |
                                         (std::size_t{static_cast<unsigned char>(heap_[offset + 1])} << 8);
               if (count > heap_.size() - offset - 2)
                  return fail(outside);
               bytes = heap_.subspan(offset + 2, count);
            }
            std::string json;
            bool        has_unknown = false;
            const auto  status =
               ::psio::pssz_ir::pssz_to_json(schema_.ir, type, ::psio::ijson{}, bytes, json, &has_unknown, handlers_,
                                             nullptr, &limits_);
            if (!status.ok())
               return fail("an argument value that is not valid: " + std::string{status.error().what});
            if (has_unknown)
               // Fields the schema does not know cannot be written as text.
               return fail("an argument value with fields its type does not have");
            std::string why;
            return graphql_value(schema_.ir, type, json, out, why) || fail(std::move(why));
         }

        public:
         std::string out{};
         std::string error{};
         std::size_t key = 0;

         text_writer(const published_schema& schema, std::span<const char> units, std::span<const char> heap,
                     const std::vector<std::string>& keys, const ::psio::pssz_ir::CustomHandlers* handlers,
                     std::span<const char> parameters = {}, const std::vector<parameter>* names = nullptr)
             : schema_(schema),
               units_(units),
               heap_(heap),
               keys_(keys),
               handlers_(handlers),
               parameters_(parameters),
               used_(parameters.size() / 4, nullptr),
               names_(names)
         {
         }

         // The definitions of the parameters, as
         // `($a: Int!, $b: String = "x") `. The body is written already:
         // what uses a parameter says its type.
         bool definitions(std::string& text)
         {
            std::string body = std::move(out);
            out              = "(";
            for (std::size_t number = 0; number < used_.size(); ++number)
            {
               const argument* arg = used_[number];
               if (!arg)
                  return fail("a parameter that no argument uses");
               const auto u16 = [&](std::size_t at)
               {
                  return static_cast<std::size_t>(static_cast<unsigned char>(parameters_[at]) |
                                                  (static_cast<unsigned char>(parameters_[at + 1]) << 8));
               };
               const std::size_t flags = u16(4 * number), fallback = u16(4 * number + 2);
               if (flags & ~std::size_t{PARAM_REQUIRED | PARAM_DEFAULT})
                  return fail("malformed pql");
               if (number)
                  out += ", ";
               out.push_back('$');
               if (!parameter_name(number))
                  return false;
               out += ": ";
               out += arg->type_name;
               if (flags & PARAM_REQUIRED)
                  out.push_back('!');
               else if (!arg->optional && !(flags & PARAM_DEFAULT))
                  return fail("a parameter that may be null for an argument that is required");
               if (flags & PARAM_DEFAULT)
               {
                  out += " = ";
                  if (!heap_value(arg->type, fallback))
                     return false;
               }
               else if (fallback != 0)
                  return fail("malformed pql");
            }
            out += ") ";
            text = std::move(out);
            out  = std::move(body);
            return true;
         }

         // The selection set `[begin, end)` on an object type, as `{ ... }`.
         bool set(std::uint32_t object_index, std::size_t begin, std::size_t end, std::size_t depth)
         {
            if (depth > max_nesting)
               return fail("selection sets nested too deeply");
            if (begin >= end)
               return fail("an empty selection set");
            if (object_index >= schema_.objects.size())
               return fail("malformed pql");
            const object_type& object = schema_.objects[object_index];
            out += "{\n";
            std::size_t at = begin;
            while (at < end)
            {
               std::uint16_t unit = 0;
               if (!next(at, end, unit))
                  return false;
               if (unit & 0xC000)
                  return fail("malformed pql");
               indent(depth + 1);
               if ((unit & 0x0FFF) == TYPENAME)
               {
                  if (unit & (SET | ARGS))
                     return fail("malformed pql");
                  if (!alias("__typename"))
                     return false;
                  out += "__typename\n";
                  continue;
               }
               const std::size_t slot = unit & 0x0FFF;
               if (slot >= object.slots.size() || !object.slots[slot])
                  return fail("no such field");
               const field& f = *object.slots[slot];
               if (!alias(f.name))
                  return false;
               out += f.name;
               std::uint32_t   child_index = 0;
               const composite child       = composite_of(f.type, child_index);
               if ((child != composite::none) != ((unit & SET) != 0))
                  return fail("a selection set exactly where a field is an object");
               std::uint16_t length = 0;
               if ((unit & SET) && !next(at, end, length))
                  return false;
               if (unit & ARGS)
               {
                  if (!arguments(f, at, end))
                     return false;
               }
               else if (std::any_of(f.args.begin(), f.args.end(), [](const argument& a) { return !a.optional; }))
                  return fail("a required argument is missing");
               if (length > end - at)
                  return fail("a selection set longer than its parent");
               if (child != composite::none)
               {
                  out.push_back(' ');
                  if (!(child == composite::object ? set(child_index, at, at + length, depth + 1)
                                                   : unions(child_index, at, at + length, depth + 1)))
                     return false;
               }
               at += length;
               out.push_back('\n');
            }
            indent(depth);
            out.push_back('}');
            return true;
         }
      };
   }  // namespace client_detail

   // The schema in GraphQL's schema definition language.
   //
   // In order: a `schema { .. }` block when the roots are not the types
   // named `Query` and `Mutation`; a `scalar` for each leaf name GraphQL
   // does not define, in order of first use; each object type in schema
   // order with its fields in slot order (hidden slots are left out); each
   // union. The text depends on the schema alone.
   inline std::string to_sdl(const published_schema& schema)
   {
      namespace cd = client_detail;
      std::string            out;
      const std::string_view query = cd::object_name(schema, schema.query);
      const std::optional<std::string_view> mutation =
         schema.mutation ? std::optional{cd::object_name(schema, *schema.mutation)} : std::nullopt;
      // Without a `schema` block the roots are found by name, so one is
      // needed when a root has another name, and when a type that is not
      // the mutation root is named `Mutation`.
      const bool by_name =
         query == "Query" &&
         (mutation ? *mutation == "Mutation"
                   : std::none_of(schema.objects.begin(), schema.objects.end(),
                                  [](const object_type& o) { return o.name == "Mutation"; }));
      if (!by_name)
      {
         out += "schema {\n  query: ";
         out += query;
         if (mutation)
         {
            out += "\n  mutation: ";
            out += *mutation;
         }
         out += "\n}\n\n";
      }
      const auto        scalars  = cd::scalars(schema);
      const std::size_t built_in = std::size(cd::built_in_scalars);
      for (std::size_t i = built_in; i < scalars.size(); ++i)
      {
         out += "scalar ";
         out += scalars[i];
         out += "\n\n";
      }
      for (const object_type& object : schema.objects)
      {
         out += "type ";
         out += object.name;
         if (std::none_of(object.slots.begin(), object.slots.end(), [](const auto& s) { return s.has_value(); }))
         {
            // `type X {}` is not SDL; a type with no fields is written bare.
            out += "\n\n";
            continue;
         }
         out += " {\n";
         for (const auto& slot : object.slots)
         {
            if (!slot)
               continue;
            out += "  ";
            out += slot->name;
            if (!slot->args.empty())
            {
               out.push_back('(');
               for (std::size_t i = 0; i < slot->args.size(); ++i)
               {
                  if (i)
                     out += ", ";
                  out += slot->args[i].name;
                  out += ": ";
                  out += slot->args[i].type_name;
                  if (!slot->args[i].optional)
                     out.push_back('!');
               }
               out.push_back(')');
            }
            out += ": ";
            cd::sdl_type(schema, slot->type, out);
            out.push_back('\n');
         }
         out += "}\n\n";
      }
      for (const union_type& u : schema.unions)
      {
         out += "union ";
         out += u.name;
         for (std::size_t i = 0; i < u.members.size(); ++i)
         {
            out += i == 0 ? " = " : " | ";
            out += cd::object_name(schema, u.members[i]);
         }
         out += "\n\n";
      }
      // One newline at the end, not two.
      while (out.ends_with("\n\n"))
         out.pop_back();
      return out;
   }

   // The GraphQL text of a compiled query.
   //
   // Compiling the result against the same `schema` (and `handlers`, and no
   // variables) gives the same `pql`, byte for byte, and the same `keys`,
   // for any `query` the compiler produced. A response key is written as an
   // alias only where it differs from the field's name; a mutation starts
   // with `mutation`; what is selected on a union is written as
   // `... on Member { ... }` for each member; an argument value in the heap
   // is decoded with the schema and written as a literal. Fragments,
   // directives and the variables that were given a value when the query
   // was compiled are not recovered: pql does not hold them. The parameters
   // of a prepared query are written as its variables again —
   // `query($id: Int!, $first: Int = 25) {` — each with the type of the
   // argument it is given to and its default, and preparing that text
   // (prepare()) gives the same pql. Their names are `query.parameters`';
   // `$p0`, `$p1`, … when that is empty.
   //
   // `query.pql` and `query.keys` need not come from the compiler: anything
   // that is not a well-formed query against `schema` is an error.
   inline std::expected<std::string, std::string> to_graphql(
      const published_schema& schema, const compiled_query& query,
      const ::psio::pssz_ir::CustomHandlers* handlers = nullptr)
   {
      PSIO_PQL_CLIENT_TRY
      {
         const std::span<const char> pql{query.pql};
         if (pql.size() < 8 || pql[0] != 'p' || pql[1] != 1)
            return std::unexpected(std::string{"not a pql query"});
         const auto u16 = [&](std::size_t at)
         {
            return static_cast<std::size_t>(static_cast<unsigned char>(pql[at]) |
                                            (static_cast<unsigned char>(pql[at + 1]) << 8));
         };
         const std::size_t parameter_count = static_cast<unsigned char>(pql[3]);
         const std::size_t unit_count      = u16(4);
         const std::size_t units_end       = 8 + 2 * unit_count;
         const std::size_t heap_at         = units_end + 4 * parameter_count;
         if (pql.size() != heap_at + u16(6))
            return std::unexpected(std::string{"the size does not match the header"});
         std::uint32_t    root = schema.query;
         std::string_view prefix;
         if (pql[2] == 1)
         {
            if (!schema.mutation)
               return std::unexpected(std::string{"a mutation for a schema that has none"});
            root   = *schema.mutation;
            prefix = parameter_count ? "mutation" : "mutation ";
         }
         else if (pql[2] != 0)
            return std::unexpected(std::string{"not a pql query"});
         else if (parameter_count)
            prefix = "query";
         if (!query.parameters.empty() && query.parameters.size() != parameter_count)
            return std::unexpected(std::string{"the parameter names are not one per parameter"});
         client_detail::text_writer writer{schema,     pql.subspan(8, 2 * unit_count),
                                           pql.subspan(heap_at), query.keys,
                                           handlers,   pql.subspan(units_end, 4 * parameter_count),
                                           &query.parameters};
         if (!writer.set(root, 0, unit_count, 0))
            return std::unexpected(std::move(writer.error));
         if (writer.key != query.keys.size())
            return std::unexpected(std::string{"more keys than fields"});
         std::string text{prefix};
         if (parameter_count)
         {
            std::string definitions;
            if (!writer.definitions(definitions))
               return std::unexpected(std::move(writer.error));
            text += definitions;
         }
         text += writer.out;
         return text;
      }
      PSIO_PQL_CLIENT_CATCH(return std::unexpected(std::string{caught_.what()});)
   }

   // ── A client over a transport that carries bytes ──────────────────────

   // What a client asks its transport to send.
   struct post
   {
      enum class kind : std::uint8_t
      {
         schema,  // fetch the service's published schema bytes
         query,   // send `body` and return the answer bytes
      };
      kind                  what = kind::schema;
      std::span<const char> body{};
   };
   using transport = std::function<std::expected<std::vector<char>, std::string>(const post&)>;

   // What client::try_graphql has for a query.
   struct outcome
   {
      enum class kind : std::uint8_t
      {
         answer,        // `text` is the GraphQL response
         not_compiled,  // `text` is why the query does not compile; nothing was sent
      };
      kind        what = kind::answer;
      std::string text;
   };

   // GraphQL text in, GraphQL JSON out. It keeps the service's schema once
   // it has it, compiles each query against it, and reads the answer. When
   // the service says the query was compiled for other field definitions
   // (it was upgraded), the schema is fetched again and the query compiled
   // again, once.
   class client
   {
      struct held
      {
         published_schema schema;
         std::uint32_t    hash = 0;
      };
      std::optional<held> published_{};
      bool                plain_ = false;

      static std::expected<held, std::string> fetch(const transport& send)
      {
         if (!send)
            return std::unexpected(std::string{"the client has no transport"});
         auto bytes = send(post{post::kind::schema, {}});
         if (!bytes)
            return std::unexpected(std::move(bytes.error()));
         auto schema = read_schema(*bytes);
         if (!schema)
            return std::unexpected("the service's schema cannot be read: " + schema.error());
         return held{std::move(*schema), schema_hash(*bytes)};
      }
      // Whether the schema held is the one the service publishes now. When
      // it is not, the new one replaces it.
      std::expected<bool, std::string> is_current(const transport& send)
      {
         auto fresh = fetch(send);
         if (!fresh)
            return std::unexpected(std::move(fresh.error()));
         const bool current = published_ && published_->hash == fresh->hash;
         published_         = std::move(*fresh);
         return current;
      }

     public:
      client() = default;

      // A client that writes every 64-bit integer as a JSON number.
      static client plain_json()
      {
         client out;
         out.plain_ = true;
         return out;
      }

      // The schema in use, if one was fetched.
      const published_schema* schema() const noexcept { return published_ ? &published_->schema : nullptr; }

      // Runs `text`. A value is always a GraphQL response: `{"data":...}`,
      // with `"errors"` when fields failed, or `{"errors":[...]}` when the
      // query does not compile or the service refused it. An error is a
      // failure of the transport or an answer that cannot be read.
      std::expected<std::string, std::string> graphql(std::string_view       text,
                                                      const transport&       send,
                                                      const compile_options& options = {})
      {
         auto result = try_graphql(text, send, options);
         if (!result)
            return std::unexpected(std::move(result.error()));
         if (result->what == outcome::kind::not_compiled)
            return request_error(result->text);
         return std::move(result->text);
      }

      // graphql(), telling a query that does not compile apart from one
      // that was answered: a caller with another way to send the text can
      // then use it.
      std::expected<outcome, std::string> try_graphql(std::string_view       text,
                                                      const transport&       send,
                                                      const compile_options& options = {})
      {
         if (!send)
            return std::unexpected(std::string{"the client has no transport"});
         for (int attempt = 0; attempt < 2; ++attempt)
         {
            if (!published_)
            {
               auto fetched = fetch(send);
               if (!fetched)
                  return std::unexpected(std::move(fetched.error()));
               published_ = std::move(*fetched);
            }
            // A question about the schema is answered from the schema: the
            // service has nothing that could.
            if (is_introspection(text))
               return outcome{outcome::kind::answer, introspect(published_->schema, text, options.variables)};
            auto query = compile(published_->schema, text, options);
            if (!query)
            {
               // A query that does not compile against a stale schema may
               // compile against the current one: ask before refusing it.
               if (attempt == 0)
               {
                  const auto current = is_current(send);
                  if (!current)
                     return std::unexpected(current.error());
                  if (!*current)
                     continue;
               }
               return outcome{outcome::kind::not_compiled, query.error().to_string()};
            }
            const std::vector<char> body   = query->signed_query();
            auto                    answer = send(post{post::kind::query, body});
            if (!answer)
               return std::unexpected(std::move(answer.error()));
            if (answer->size() == 1 && (*answer)[0] == 2)
            {
               // The service was upgraded since the schema was fetched: get
               // the new one and compile again. If it publishes the schema
               // already held, compiling again would change nothing.
               if (attempt == 0)
               {
                  const auto current = is_current(send);
                  if (!current)
                     return std::unexpected(current.error());
                  if (!*current)
                     continue;
               }
               return outcome{outcome::kind::answer,
                              request_error("the service refused the query as compiled for other field "
                                            "definitions than the ones it publishes")};
            }
            auto json = read_answer(published_->schema, *query, *answer, read_options{options.handlers, plain_});
            if (!json)
               return std::unexpected(std::move(json.error()));
            return outcome{outcome::kind::answer, std::move(*json)};
         }
         return std::unexpected(std::string{"the service's schema changed while the query was being sent"});
      }
   };

#undef PSIO_PQL_CLIENT_TRY
#undef PSIO_PQL_CLIENT_CATCH
}  // namespace psio::graphql::pql
