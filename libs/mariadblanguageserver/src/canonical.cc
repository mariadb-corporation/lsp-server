/*
 * Copyright (c) 2026, MariaDB plc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2.0,
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,  but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
 * the GNU General Public License, version 2.0, for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "mdbls/canonical.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mdbls/keywords.h"
#include "mdbls/sql_mode.h"
#include "mdbls/syntax_tree.h"
#include "mdbparse.h"
#include "text_util.h"

// How a key is made (docs/canonical-format.md, docs/plans/canonical-keys.md):
//
// The text is parsed with the server's grammar and the tree turned into a
// small expression tree (`Ir`): an operator or a leaf.  Rules with a meaning
// of their own build it (columns resolved to their table, grouping
// parentheses gone, AND and OR chains flattened, NOT folded into the
// comparison it negates, the server's rewrites of calls and joins applied);
// every other node of the grammar keeps its tokens, keywords by their
// grammar symbol (NOW and CURRENT_TIMESTAMP are one token) and names and
// literals by their value.  The tree printed is the key.
//
// The rules are applied to both texts, what was written and what the server
// stored, since the stored text is SQL the server reads again.  A rule is
// only ever one the server applies itself, so it never makes two different
// meanings equal.  Where no rule is sure, the key is refused with a reason.

namespace mdbls {

namespace {

constexpr uint32_t npos = Syntax_tree::npos;

// ---------------------------------------------------------------- failures

struct Fail {
  std::string reason;
  std::string detail;
};

[[noreturn]] void fail(std::string reason, std::string detail) {
  throw Fail{std::move(reason), std::move(detail)};
}

// ---------------------------------------------------------------- the tree

struct Ir {
  std::string op;
  std::vector<Ir> args;
  bool call = false;    // printed with its arguments in parentheses
  bool column = false;  // a column reference (a leaf)
};

Ir leaf(std::string s) { return Ir{std::move(s), {}, false, false}; }
Ir make(std::string op, std::vector<Ir> args) {
  return Ir{std::move(op), std::move(args), true, false};
}

bool is_op(const Ir &x, std::string_view op) { return x.call && x.op == op; }

void print(const Ir &x, std::string *out) {
  *out += x.op;
  if (!x.call) return;
  out->push_back('(');
  for (size_t i = 0; i < x.args.size(); ++i) {
    if (i > 0) out->push_back(',');
    print(x.args[i], out);
  }
  out->push_back(')');
}

std::string quote_string(std::string_view s) {
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'' || c == '\\') out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

// ---------------------------------------------------------------- literals

// 0x41, X'41', 0b101 and b'101' as the bytes they spell: 0x41, 0x05.
std::string hex_value(std::string_view tok) {
  const auto bytes = hex_literal_bytes(tok);
  if (!bytes) return lower(tok);
  static const char k[] = "0123456789abcdef";
  std::string hex = "0x";
  for (const char b : *bytes) {
    const auto v = static_cast<unsigned char>(b);
    hex.push_back(k[v >> 4]);
    hex.push_back(k[v & 15]);
  }
  return hex;
}

std::string integer_value(std::string_view tok) {
  size_t i = 0;
  while (i + 1 < tok.size() && tok[i] == '0') ++i;
  return std::string(tok.substr(i));
}

// ---------------------------------------------------------------- dates

struct Datetime {
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
};

// 'YYYY-M-D' or 'YYYY-M-D h:m:s' (one or two digits each but the year), a
// valid date: what the server reads the same in every sql_mode and time
// zone.  Anything else, fractions of a second too, is no date here.
std::optional<Datetime> parse_datetime(std::string_view s) {
  std::vector<int> parts;
  std::vector<char> seps;
  size_t i = 0;
  while (i < s.size()) {
    const size_t start = i;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0) ++i;
    const size_t len = i - start;
    if (len == 0 || len > (parts.empty() ? 4 : 2)) return std::nullopt;
    if (parts.empty() && len != 4) return std::nullopt;
    parts.push_back(std::stoi(std::string(s.substr(start, len))));
    if (i < s.size()) seps.push_back(s[i++]);
  }
  static const std::string k_date = "--", k_datetime = "-- ::";
  const std::string got(seps.begin(), seps.end());
  if (!(parts.size() == 3 && got == k_date) && !(parts.size() == 6 && got == k_datetime)) {
    return std::nullopt;
  }
  Datetime d;
  d.year = parts[0];
  d.month = parts[1];
  d.day = parts[2];
  if (parts.size() == 6) {
    d.hour = parts[3];
    d.minute = parts[4];
    d.second = parts[5];
  }
  static const int k_days[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (d.year % 4 == 0 && d.year % 100 != 0) || d.year % 400 == 0;
  if (d.year < 1 || d.month < 1 || d.month > 12 || d.day < 1 ||
      d.day > (d.month == 2 && !leap ? 28 : k_days[d.month - 1]) || d.hour > 23 ||
      d.minute > 59 || d.second > 59) {
    return std::nullopt;
  }
  return d;
}

// TO_DAYS(): the days since year 0 (TO_DAYS('1970-01-01') is 719528).
long long to_days(const Datetime &d) {
  // days_from_civil, H. Hinnant
  const long long y = d.month <= 2 ? d.year - 1 : d.year;
  const long long era = y / 400;
  const long long yoe = y - era * 400;
  const long long doy = (153 * (d.month + (d.month > 2 ? -3 : 9)) + 2) / 5 + d.day - 1;
  const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468 + 719528;
}

std::string datetime_text(const Datetime &d) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d", d.year, d.month, d.day, d.hour,
                d.minute, d.second);
  return buf;
}

// ---------------------------------------------------------------- columns

const Canonical_column *find_column(const Canonical_table &table, std::string_view name) {
  for (const auto &c : table.columns) {
    if (iequals(c.name, name)) return &c;
  }
  return nullptr;
}

// `type`: a lower-cased column_type.
bool is_integral_type(std::string_view type) {
  for (const std::string_view p : {"tinyint", "smallint", "mediumint", "int", "bigint"}) {
    if (type.starts_with(p)) return true;
  }
  return false;
}

// ---------------------------------------------------------------- functions

struct Native {
  const char *name;
  int arity;  // -1: any count; -2: only the name is known
  const char *cls;
  const char *perm;
};

// The table's func_name() column is for its reader only.
#define CF(n, a, c, f, p) {n, a, c, p},
#define NF(n) {n, -2, "", ""},
const Native k_natives[] = {
#include "canonical_functions.inc"
};
#undef CF
#undef NF

// The item a call of the native function `name` (upper case) builds, with
// its arguments in the item's order; nullopt, and `args` untouched, when
// `name` is no native function.
std::optional<Ir> native(std::string_view name, std::vector<Ir> &args) {
  const Native *any = nullptr;
  bool known = false;
  for (const auto &n : k_natives) {
    if (name != n.name) continue;
    known = true;
    if (n.arity == static_cast<int>(args.size())) {
      std::vector<Ir> placed;
      if (*n.perm == '\0') {
        placed = std::move(args);
      } else {
        for (const char *p = n.perm; *p != '\0'; ++p) {
          if (*p >= '0' && *p <= '9') placed.push_back(args[static_cast<size_t>(*p - '0')]);
        }
      }
      return make(std::string("f:") + n.cls, std::move(placed));
    }
    if (n.arity == -1) any = &n;
  }
  if (any != nullptr) return make(std::string("f:") + any->cls, std::move(args));
  if (known) return make("n:" + std::string(name), std::move(args));
  return std::nullopt;
}

Ir native_call(std::string_view name, std::vector<Ir> args) {
  if (auto x = native(name, args)) return std::move(*x);
  fail("unknown-function", std::string(name));
}

// ---------------------------------------------------------------- operators

const std::map<std::string, std::string> &negations() {
  static const std::map<std::string, std::string> m = {
      {"=", "<>"},          {"<>", "="},          {"<", ">="},
      {">=", "<"},          {">", "<="},          {"<=", ">"},
      {"isnull", "isnotnull"}, {"isnotnull", "isnull"},
      {"istrue", "isnottrue"}, {"isnottrue", "istrue"},
      {"isfalse", "isnotfalse"}, {"isnotfalse", "isfalse"},
      {"in", "notin"},      {"notin", "in"},
      {"between", "notbetween"}, {"notbetween", "between"},
      {"like", "notlike"},  {"notlike", "like"},
  };
  return m;
}

// Operators whose value is a truth value: NOT NOT of one is the operand.
bool is_boolean(const Ir &x) {
  static const std::set<std::string> others = {"<=>",    "regexp", "and",         "or",
                                               "xor",    "not",    "exists",      "in_subquery",
                                               "notin_subquery"};
  return x.call && (negations().count(x.op) > 0 || others.count(x.op) > 0);
}

Ir flat(const std::string &op, std::vector<Ir> parts);

// NOT x as the server folds it (negate_expression, the neg_transformer of
// each item); nullopt when x has no negated form.
std::optional<Ir> negated(const Ir &x) {
  if (x.column) return make("=", {x, leaf("0")});  // NOT <field> is <field> = 0
  if (!x.call) return std::nullopt;
  const auto &n = negations();
  if (auto it = n.find(x.op); it != n.end()) return make(it->second, x.args);
  if (x.op == "and" || x.op == "or") {
    std::vector<Ir> parts;
    for (const auto &a : x.args) {
      auto na = negated(a);
      parts.push_back(na ? *na : make("not", {a}));
    }
    return flat(x.op == "and" ? "or" : "and", std::move(parts));
  }
  if (x.op == "not") {
    if (is_boolean(x.args[0])) return x.args[0];
    fail("unsupported", "NOT NOT of a value that is not a truth value");
  }
  if (x.op == "xor") {
    if (auto a = negated(x.args[0])) return make("xor", {*a, x.args[1]});
    if (auto b = negated(x.args[1])) return make("xor", {x.args[0], *b});
    return make("xor", {make("not", {x.args[0]}), x.args[1]});
  }
  return std::nullopt;
}

Ir negate(const Ir &x) {
  if (auto n = negated(x)) return *n;
  return make("not", {x});
}

// An operand of AND or OR: a bare column is <column> <> 0, as the server
// rewrites it (Item_cond::fix_fields).
Ir truth_operand(Ir x) {
  if (x.column) return make("<>", {std::move(x), leaf("0")});
  return x;
}

Ir flat(const std::string &op, std::vector<Ir> parts) {
  std::vector<Ir> out;
  for (auto &p : parts) {
    if (is_op(p, op)) {
      for (auto &a : p.args) out.push_back(std::move(a));
    } else {
      out.push_back(truth_operand(std::move(p)));
    }
  }
  if (out.size() == 1) return std::move(out[0]);
  return make(op, std::move(out));
}

// ---------------------------------------------------------------- the walker

std::string_view sym_name(int symbol) { return grammar::name(symbol); }

bool is_ident_wrapper(std::string_view n) {
  static const std::set<std::string_view> names = {
      "label_ident",  "charset_name",  "collation_name", "field_ident",  "window_name",
      "opt_ident",    "ident_or_text", "udt_name",       "old_or_new_charset_name",
      "ident_table_alias"};
  return n.starts_with("ident") || n.starts_with("IDENT") || n.starts_with("keyword_") ||
         n.starts_with("non_reserved_keyword") || n.starts_with("reserved_keyword") ||
         names.count(n) > 0;
}

struct Scope_table {
  std::string visible;               // lower-cased; "" in an expression's scope
  std::vector<std::string> columns;  // as the catalog writes them
  bool known = false;
};

struct Scope {
  std::vector<Scope_table> tables;
  std::map<std::string, size_t> coalesced;  // USING / NATURAL column -> its table
  bool no_star = false;                     // a RIGHT JOIN, USING or NATURAL
  bool barrier = false;                     // ORDER BY of a set operation
  bool expression = false;                  // an expression's table
  std::string missing_table;                // an expression's table the catalog lacks
  std::set<std::string> aliases;            // explicit select aliases, lower-cased
  bool alias_clause = false;                // in GROUP BY, HAVING, ORDER BY
  std::map<std::string, uint32_t> windows;  // WINDOW w AS (...)
};

struct Cte {
  std::string name;  // lower-cased
  std::vector<std::string> columns;
  bool known = false;
};

struct Query_out {
  Ir key;
  std::vector<std::string> names;
  bool names_known = false;
};

// What one key's walkers share, the walkers of the views it reads included.
struct Context {
  Context(const Canonical_catalog &c, const Canonical_options &o, Parser_cache &p)
      : catalog(c), options(o), cache(p),
        backslash_escapes((sql_mode_bits(o.sql_mode) & k_no_backslash_escapes) == 0) {}
  const Canonical_catalog &catalog;
  const Canonical_options &options;
  Parser_cache &cache;
  bool backslash_escapes;
  // A view's output names by its lower-cased name and the depth they were
  // read at, so a view read several times is parsed once.
  std::map<std::pair<std::string, int>, std::optional<std::vector<std::string>>> view_names;
};

class Canon {
 public:
  Canon(Context &context, std::string_view sql, const Syntax_tree &tree, int depth)
      : m_context(context), m_catalog(context.catalog), m_sql(sql), m_tree(tree), m_depth(depth) {}

  // view_select: the view's query and its check option.
  Query_out view(uint32_t view_select, const std::optional<std::vector<std::string>> &columns) {
    const auto c = kids(view_select);
    Query_out q = query_expression(c.at(0), true, nullptr);
    if (columns && !columns->empty()) {
      // CREATE VIEW v (k, l) AS SELECT id, a is stored as SELECT id AS k, a AS l.
      if (!q.names_known || q.names.size() != columns->size()) {
        fail("unsupported", "the view's column list and its select list differ in length");
      }
      rename(&q.key, *columns);
      q.names = *columns;
    }
    if (c.size() > 1) {
      const auto opt = kids(c[1]);
      if (!opt.empty()) {
        const bool local = std::any_of(opt.begin(), opt.end(),
                                       [&](uint32_t k) { return is(k, "LOCAL_SYM"); });
        q.key = make("check_option", {q.key, leaf(local ? "local" : "cascaded")});
      }
    }
    return q;
  }

  // The output names of the query `key` made with names, replaced.
  static void rename(Ir *key, const std::vector<std::string> &names) {
    if (is_op(*key, "select")) {
      for (auto &part : key->args) {
        if (!is_op(part, "items")) continue;
        for (size_t i = 0; i < part.args.size() && i < names.size(); ++i) {
          if (is_op(part.args[i], "as")) part.args[i].args[1] = leaf(backtick_quote(names[i]));
        }
      }
      return;
    }
    if (is_op(*key, "with")) {
      rename(&key->args.back(), names);
    } else if (key->call && !key->args.empty() && key->op != "values") {
      rename(&key->args[0], names);  // a set operation's first query, a unit
    }
  }

  // The scope of an expression of `table`, or of the table `missing` names
  // when the catalog lacks it.
  void push_expression_scope(const Canonical_table *table, const std::string &missing) {
    Scope s;
    s.expression = true;
    s.missing_table = missing;
    Scope_table st;
    if (table != nullptr) {
      for (const auto &c : table->columns) st.columns.push_back(c.name);
      st.known = true;
    }
    s.tables.push_back(std::move(st));
    m_scopes.push_back(std::move(s));
  }

  // An expression of `table` (the select items of SELECT <text>);
  // `missing`: the table the item names when the catalog lacks it.
  Ir expression(uint32_t select_item_list, const Canonical_table *table,
                const std::string &missing = {}) {
    push_expression_scope(table, missing);
    std::vector<Ir> items;
    for (const uint32_t it : list(select_item_list, "select_item")) {
      const auto c = kids(it);  // expr select_alias
      if (c.empty() || !is(c[0], "expr") || (c.size() > 1 && !empty(c[1]))) {
        fail("syntax-error", "not an expression");
      }
      items.push_back(ex(c[0]));
    }
    m_scopes.pop_back();
    if (items.size() == 1) return std::move(items[0]);
    return make("list", std::move(items));
  }

  // A table's PARTITION BY clause (the `partition` node after PARTITION):
  // the form SHOW CREATE TABLE writes back (generate_partition_syntax in the
  // server's sql_partition.cc), with what it folds folded on both sides.
  Ir partitioning(uint32_t partition, const Canonical_table *table, const std::string &missing) {
    m_part_table = table;
    m_part_columns.clear();
    push_expression_scope(table, missing);

    const auto c = kids(partition);  // BY part_type_def opt_num_parts opt_sub_part part_defs
    const Ir type = part_type(c.at(1));

    std::optional<unsigned long long> parts;
    if (!empty(c[2])) parts = count(kids(c[2])[1]);
    std::optional<Ir> sub;
    std::optional<unsigned long long> subparts;
    if (!empty(c[3])) {
      // SUBPARTITION BY opt_linear HASH part_func | KEY opt_key_algo ( fields )
      const auto sc = kids(c[3]);
      sub = is(sc[3], "HASH_SYM") ? hash(!empty(sc[2]), sc[4]) : key(!empty(sc[2]), sc[4], sc[6]);
      if (!empty(sc.back())) subparts = count(kids(sc.back())[1]);
    }

    std::vector<Ir> defs;
    if (!empty(c[4])) {
      for (const uint32_t d : list(kids(c[4])[1], "part_definition")) defs.push_back(part_definition(d));
    }
    m_scopes.pop_back();
    // A partition with its subpartitions listed has them as its 4th argument.
    const bool listed_subparts =
        std::any_of(defs.begin(), defs.end(), [](const Ir &d) { return d.args.size() == 4; });

    // PARTITIONS n is written back only without a list of partitions, and
    // then also when it is the default: 1, 2 for SYSTEM_TIME.
    std::vector<Ir> out{type};
    if (defs.empty()) {
      const unsigned long long n = parts.value_or(type.op == "system_time" ? 2 : 1);
      out.push_back(make("partitions", {leaf(std::to_string(n))}));
    }
    if (sub) {
      out.push_back(*sub);
      if (!listed_subparts) {
        out.push_back(make("subpartitions", {leaf(std::to_string(subparts.value_or(1)))}));
      }
    }
    if (!defs.empty()) out.push_back(make("defs", std::move(defs)));
    return make("partition", std::move(out));
  }

 private:
  // ------------------------------------------------------------ tree access

  std::string_view name(uint32_t n) const { return sym_name(m_tree.node(n).symbol); }
  bool is(uint32_t n, std::string_view s) const { return name(n) == s; }
  std::string_view text(uint32_t n) const { return m_tree.text(m_sql, n); }
  bool empty(uint32_t n) const { return m_tree.node(n).token_count == 0; }
  std::string string_value(std::string_view tok) const {
    return string_literal_value(tok, m_context.backslash_escapes);
  }

  // The children of `n` without mid-rule actions and remember_* markers.
  std::vector<uint32_t> kids(uint32_t n) const {
    std::vector<uint32_t> out;
    for (const uint32_t c : m_tree.children(n)) {
      const auto nm = name(c);
      if (nm.starts_with("$@") || nm.starts_with("@") || nm.starts_with("remember_")) continue;
      out.push_back(c);
    }
    return out;
  }

  // The children's symbols, joined by spaces: the rule's right-hand side.
  std::string sig(uint32_t n) const {
    std::string s;
    for (const uint32_t c : kids(n)) {
      if (!s.empty()) s.push_back(' ');
      s += name(c);
    }
    return s;
  }

  // The `item` nodes of a left-recursive list `n` (a, list ',' a, ...).
  std::vector<uint32_t> list(uint32_t n, std::string_view item) const {
    return m_tree.find_all(n, grammar::symbol(item));
  }

  // The nodes of `n`'s subtree that `match`, in document order, not
  // descending into a match.
  template <typename Match>
  std::vector<uint32_t> collect(uint32_t n, Match match) const {
    std::vector<uint32_t> out;
    std::vector<uint32_t> todo{n};
    while (!todo.empty()) {
      const uint32_t x = todo.back();
      todo.pop_back();
      if (match(x)) {
        out.push_back(x);
        continue;
      }
      const auto c = m_tree.children(x);
      for (auto it = c.rbegin(); it != c.rend(); ++it) todo.push_back(*it);
    }
    return out;
  }

  // The names of a column name list: (a, b).
  std::vector<std::string> name_list(uint32_t n) const {
    std::vector<std::string> out;
    for (const uint32_t x : collect(n, [&](uint32_t x) { return is(x, "ident_sys_alloc") || is(x, "ident"); })) {
      out.push_back(ident(x));
    }
    return out;
  }

  // The unquoted name an identifier node spells.
  std::string ident(uint32_t n) const {
    const std::string_view t = text(n);
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') return string_value(t);
    return unquote_identifier(t);
  }

  bool ident_context(uint32_t n) const {
    for (uint32_t p = n; p != npos; p = m_tree.node(p).parent) {
      if (m_tree.node(p).token_count != 1) return false;
      if (is_ident_wrapper(name(p))) return true;
    }
    return false;
  }

  Ir names_ir(const std::vector<std::string> &names) const {
    std::vector<Ir> v;
    for (const auto &s : names) v.push_back(leaf(backtick_quote(s)));
    return make("names", std::move(v));
  }

  // ------------------------------------------------------------ generic

  Ir token(uint32_t n) const {
    const std::string_view s = name(n);
    const std::string_view t = text(n);
    if (ident_context(n)) return leaf(backtick_quote(lower(unquote_identifier(t))));
    if (s == "TEXT_STRING") return leaf(quote_string(string_value(t)));
    if (s == "NCHAR_STRING") return leaf("n" + quote_string(string_value(t.substr(1))));
    if (s == "NUM" || s == "LONG_NUM" || s == "ULONGLONG_NUM") return leaf(integer_value(t));
    if (s == "DECIMAL_NUM") return leaf(t.starts_with(".") ? "0" + std::string(t) : std::string(t));
    if (s == "FLOAT_NUM") return leaf(lower(t));
    if (s == "HEX_NUM" || s == "HEX_STRING" || s == "BIN_NUM") return leaf(hex_value(t));
    if (s == "UNDERSCORE_CHARSET") return leaf(lower(t));
    return leaf(std::string(s));
  }

  std::optional<Ir> generic(uint32_t n) {
    if (m_tree.is_token(n)) return token(n);
    std::vector<Ir> parts;
    for (const uint32_t c : kids(n)) {
      if (auto x = any(c)) parts.push_back(std::move(*x));
    }
    if (parts.empty()) return std::nullopt;
    if (parts.size() == 1) return std::move(parts[0]);
    return make("g:" + std::string(name(n)), std::move(parts));
  }

  Ir ex(uint32_t n) {
    auto x = any(n);
    if (!x) fail("syntax-error", "an empty expression");
    return std::move(*x);
  }

  std::optional<Ir> any(uint32_t n) {
    // Each level of a text's nesting costs a few frames: refuse a text
    // nested deeper than any view needs rather than run out of stack.
    struct Depth {
      int &d;
      explicit Depth(int &x) : d(x) {
        if (++d > 4000) fail("unsupported", "the text is nested too deeply");
      }
      ~Depth() { --d; }
    } depth(m_nesting);
    if (m_tree.is_token(n)) return token(n);
    if (empty(n)) return std::nullopt;
    const std::string_view nm = name(n);
    if (nm == "expr") return expr(n);
    if (nm == "boolean_test") return boolean_test(n);
    if (nm == "predicate") return predicate(n);
    if (nm == "bit_expr") return bit_expr(n);
    if (nm == "simple_expr") return simple_expr(n);
    if (nm == "mysql_concatenation_expr") {
      if (kids(n).size() == 1) return ex(kids(n)[0]);
      fail("unsupported", "||  as a concatenation operator");
    }
    if (nm == "string_factor_expr") {
      const auto c = kids(n);
      if (c.size() == 1) return ex(c[0]);
      return make("collate", {ex(c[0]), leaf(backtick_quote(lower(ident(c[2]))))});
    }
    if (nm == "primary_expr") return primary_expr(n);
    if (nm == "primary_base_expr") return primary_base_expr(n);
    if (nm == "column_default_non_parenthesized_expr") return non_parenthesized(n);
    if (nm == "simple_ident" || nm == "simple_ident_nospvar") return column(n);
    if (nm == "literal" || nm == "text_literal" || nm == "temporal_literal" ||
        nm == "signed_literal") {
      return literal(n);
    }
    if (nm == "function_call_keyword" || nm == "function_call_nonkeyword" ||
        nm == "function_call_conflict") {
      return keyword_call(n);
    }
    if (nm == "function_call_generic") return generic_call(n);
    if (nm == "sum_expr") return sum_expr(n);
    if (nm == "window_func_expr") return window_func(n);
    if (nm == "subquery") return make("subquery", {subquery(n, false).key});
    if (nm == "optional_braces" || nm == "opt_time_precision" ||
        nm == "opt_default_time_precision") {
      const auto c = kids(n);
      if (c.size() == 3) return ex(c[1]);  // ( n )
      return std::nullopt;                 // nothing, or ()
    }
    if (nm == "cast_type") return cast_type(n);
    if (nm == "order_dir") {
      if (is(kids(n)[0], "ASC")) return std::nullopt;
      return leaf("DESC");
    }
    if (nm == "param_marker" || nm == "variable" || nm == "variable_aux" ||
        nm == "explicit_cursor_attr") {
      fail("unsupported", "a parameter or variable");
    }
    if (nm == "table_ident") return table_name_ir(n).first;
    return generic(n);
  }

  // ------------------------------------------------------------ expressions

  Ir expr(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    if (s == "expr or expr") return flat("or", {ex(c[0]), ex(c[2])});
    if (s == "expr and expr") return flat("and", {ex(c[0]), ex(c[2])});
    if (s == "expr XOR expr") return make("xor", {ex(c[0]), ex(c[2])});
    if (s == "NOT_SYM expr") return negate(ex(c[1]));
    if (c.size() == 1) return ex(c[0]);
    fail("unsupported", std::string(text(n)));
  }

  Ir boolean_test(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    const std::string s = sig(n);
    const bool neg = s.find(" not ") != std::string::npos;
    const std::string_view last = name(c.back());
    if (is(c[1], "IS")) {
      std::string op;
      if (last == "TRUE_SYM") op = "istrue";
      else if (last == "FALSE_SYM") op = "isfalse";
      else if (last == "UNKNOWN_SYM" || last == "NULL_SYM") op = "isnull";
      else fail("unsupported", std::string(text(n)));
      Ir x = make(op, {ex(c[0])});
      return neg ? negate(x) : x;
    }
    if (s == "boolean_test EQUAL_SYM predicate") return make("<=>", {ex(c[0]), ex(c[2])});
    if (s == "boolean_test comp_op predicate") return make(comp_op(c[1]), {ex(c[0]), ex(c[2])});
    fail("unsupported", std::string(text(n)));
  }

  std::string comp_op(uint32_t n) const {
    const std::string_view t = name(kids(n)[0]);
    if (t == "'='") return "=";
    if (t == "GE") return ">=";
    if (t == "'>'") return ">";
    if (t == "LE") return "<=";
    if (t == "'<'") return "<";
    return "<>";
  }

  Ir predicate(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    const std::string s = sig(n);
    const bool neg = is(c[1], "not");
    const size_t o = neg ? 1 : 0;  // c[1 + o] is the operator keyword
    const std::string_view op = name(c[1 + o]);
    if (op == "IN_SYM") {
      Ir left = ex(c[0]);
      if (is(c[2 + o], "subquery")) {
        return make(neg ? "notin_subquery" : "in_subquery", {left, subquery(c[2 + o], false).key});
      }
      // IN (x) of one value is x = value (handle_sql2003_note184_exception).
      std::vector<Ir> values{ex(c[3 + o])};
      if (c.size() > 5 + o) {
        for (const uint32_t e : list(c[5 + o], "expr")) values.push_back(ex(e));
      }
      if (values.size() == 1) {
        Ir v = std::move(values[0]);
        if (is_op(v, "subquery")) {
          return make(neg ? "notin_subquery" : "in_subquery", {left, v.args[0]});
        }
        return make(neg ? "<>" : "=", {left, std::move(v)});
      }
      values.insert(values.begin(), left);
      return make(neg ? "notin" : "in", std::move(values));
    }
    if (op == "BETWEEN_SYM") {
      return make(neg ? "notbetween" : "between", {ex(c[0]), ex(c[2 + o]), ex(c[4 + o])});
    }
    if (op == "SOUNDS_SYM") {
      return make("=", {native_call("SOUNDEX", {ex(c[0])}), native_call("SOUNDEX", {ex(c[3])})});
    }
    if (op == "LIKE") {
      std::vector<Ir> a{ex(c[0]), ex(c[2 + o])};
      if (c.size() > 3 + o) a.push_back(ex(c[4 + o]));
      return make(neg ? "notlike" : "like", std::move(a));
    }
    if (op == "REGEXP") {
      Ir x = make("regexp", {ex(c[0]), ex(c[2 + o])});
      return neg ? negate(x) : x;
    }
    fail("unsupported", s);
  }

  Ir bit_expr(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    const std::string s = sig(n);
    if (s == "bit_expr '+' INTERVAL_SYM expr interval") {
      return make("+interval", {ex(c[0]), ex(c[3]), ex(c[4])});
    }
    if (s == "bit_expr '-' INTERVAL_SYM expr interval") {
      return make("-interval", {ex(c[0]), ex(c[3]), ex(c[4])});
    }
    if (s == "INTERVAL_SYM expr interval '+' expr") {
      return make("+interval", {ex(c[4]), ex(c[1]), ex(c[2])});
    }
    if (c.size() == 3 && is(c[0], "bit_expr") && is(c[2], "bit_expr")) {
      static const std::map<std::string_view, std::string> ops = {
          {"'|'", "|"},     {"'&'", "&"},     {"SHIFT_LEFT", "<<"}, {"SHIFT_RIGHT", ">>"},
          {"'+'", "+"},     {"'-'", "-"},     {"'*'", "*"},         {"'/'", "/"},
          {"'%'", "mod"},   {"DIV_SYM", "div"}, {"MOD_SYM", "mod"}, {"'^'", "^"}};
      if (auto it = ops.find(name(c[1])); it != ops.end()) {
        return make(it->second, {ex(c[0]), ex(c[2])});
      }
    }
    fail("unsupported", std::string(text(n)));
  }

  Ir simple_expr(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    const std::string_view first = name(c[0]);
    if (first == "'+'") return ex(c[1]);
    if (first == "'-'") return make("neg", {ex(c[1])});
    if (first == "'~'") return make("~", {ex(c[1])});
    if (first == "not2") return negate(ex(c[1]));
    if (first == "BINARY") return make("cast", {ex(c[1]), leaf("BINARY")});
    fail("unsupported", std::string(text(n)));
  }

  Ir primary_expr(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    Ir path = leaf(quote_string(string_value(text(c[2]))));
    Ir extract = native_call("JSON_EXTRACT", {ex(c[0]), path});
    if (is(c[1], "JSON_SEPARATOR_SYM")) return extract;
    return native_call("JSON_UNQUOTE", {extract});
  }

  Ir primary_base_expr(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    if (c.size() == 3 && is(c[1], "parenthesized_expr")) {
      const auto p = kids(c[1]);
      if (p.size() == 1) return ex(p[0]);  // grouping parentheses
      std::vector<Ir> row{ex(p[0])};
      for (const uint32_t e : list(p[2], "expr")) row.push_back(ex(e));
      return make("row", std::move(row));
    }
    fail("unsupported", std::string(text(n)));
  }

  Ir non_parenthesized(uint32_t n) {
    const auto c = kids(n);
    if (c.size() == 1) return ex(c[0]);
    const std::string_view first = name(c[0]);
    const std::string s = sig(n);
    if (first == "ROW_SYM") {
      std::vector<Ir> row{ex(c[2])};
      for (const uint32_t e : list(c[4], "expr")) row.push_back(ex(e));
      return make("row", std::move(row));
    }
    if (first == "EXISTS") return make("exists", {exists_subselect(c[2])});
    if (first == "CAST_SYM") return make("cast", {ex(c[2]), ex(c[4])});
    if (s == "CONVERT_SYM '(' expr ',' cast_type ')'") return make("cast", {ex(c[2]), ex(c[4])});
    if (s == "CONVERT_SYM '(' expr USING charset_name ')'") {
      return make("convert", {ex(c[2]), leaf(backtick_quote(lower(ident(c[4]))))});
    }
    if (first == "CASE_SYM") return *generic(n);
    if (s == "NEXT_SYM VALUE_SYM FOR_SYM table_ident") return make("nextval", {ex(c[3])});
    if (s == "NEXTVAL_SYM '(' table_ident ')'") return make("nextval", {ex(c[2])});
    if (s == "PREVIOUS_SYM VALUE_SYM FOR_SYM table_ident") return make("lastval", {ex(c[3])});
    if (s == "LASTVAL_SYM '(' table_ident ')'") return make("lastval", {ex(c[2])});
    if (first == "TO_DATE") return *generic(n);
    fail("unsupported", std::string(text(n)));
  }

  // ------------------------------------------------------------ literals

  Ir literal(uint32_t n) {
    const std::string_view nm = name(n);
    const auto c = kids(n);
    if (nm == "literal") {
      if (c.size() == 1) {
        const std::string_view k = name(c[0]);
        if (k == "NULL_SYM") return leaf("NULL");
        if (k == "TRUE_SYM") return leaf("1");
        if (k == "FALSE_SYM") return leaf("0");
        return ex(c[0]);
      }
      // _charset 0x..
      return leaf(lower(text(c[0])) + hex_value(text(c[1])));
    }
    if (nm == "text_literal") {
      std::string introducer;
      bool national = false;
      const std::string value = text_literal_value(n, &introducer, &national);
      return leaf((national ? "n" : introducer) + quote_string(value));
    }
    if (nm == "temporal_literal") {
      return leaf(std::string(name(c[0])) + quote_string(string_value(text(c[1]))));
    }
    if (nm == "signed_literal") {
      Ir v = ex(c[1]);
      return is(c[0], "'-'") ? make("neg", {v}) : v;
    }
    return *generic(n);
  }

  // The value of a text_literal: its strings joined ('a' 'b' is 'ab').
  std::string text_literal_value(uint32_t n, std::string *introducer, bool *national) const {
    std::string value;
    for (uint32_t i = 0; i < m_tree.node(n).token_count; ++i) {
      const auto &tok = m_tree.tokens()[m_tree.node(n).first_token + i];
      const std::string_view s = sym_name(tok.symbol);
      const std::string_view t = m_sql.substr(tok.begin, tok.end - tok.begin);
      if (s == "UNDERSCORE_CHARSET") {
        *introducer = lower(t);
      } else if (s == "NCHAR_STRING") {
        *national = true;
        value += string_value(t.substr(1));
      } else {
        value += string_value(t);
      }
    }
    return value;
  }

  // ------------------------------------------------------------ types

  Ir cast_type(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    if (s == "cast_type_numeric") {
      const auto k = kids(c[0]);
      const std::string_view f = name(k[0]);
      if (f == "INT_SYM" || f == "SIGNED_SYM") return leaf("signed");
      if (f == "UNSIGNED") return leaf("unsigned");
      return *generic(c[0]);
    }
    if (s == "CHAR_SYM opt_field_length opt_binary") {
      std::vector<Ir> a;
      if (!empty(c[1])) a.push_back(ex(c[1]));
      std::string charset = lower(m_catalog.charset);  // the connection's
      if (!empty(c[2])) {
        const auto b = kids(kids(c[2])[0]);
        if (b.size() == 1 && is(b[0], "charset_or_alias") && kids(b[0]).size() == 2) {
          charset = lower(ident(kids(b[0])[1]));
        } else {
          return *generic(n);
        }
      }
      a.push_back(leaf("charset " + charset));
      return make("char", std::move(a));
    }
    return *generic(n);
  }

  // ------------------------------------------------------------ calls

  Ir keyword_call(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    const std::string_view first = c.empty() ? std::string_view() : name(c[0]);
    if (s == "POSITION_SYM '(' bit_expr IN_SYM expr ')'") {
      return native_call("LOCATE", {ex(c[2]), ex(c[4])});
    }
    if (first == "SUBSTRING") {
      const uint32_t ops = kids(kids(c[2])[0]).empty() ? c[2] : kids(c[2])[0];
      std::vector<Ir> a;
      for (const uint32_t k : kids(ops)) {
        if (!m_tree.is_token(k)) a.push_back(ex(k));
      }
      return make("substr", std::move(a));
    }
    if (first == "TRIM") return trim(c[2]);
    if (s == "ADDDATE_SYM '(' expr ',' expr ')'") {
      return make("+interval", {ex(c[2]), ex(c[4]), leaf("DAY_SYM")});
    }
    if (s == "SUBDATE_SYM '(' expr ',' expr ')'") {
      return make("-interval", {ex(c[2]), ex(c[4]), leaf("DAY_SYM")});
    }
    if (s == "ADDDATE_SYM '(' expr ',' INTERVAL_SYM expr interval ')'" ||
        s == "DATE_ADD_INTERVAL '(' expr ',' INTERVAL_SYM expr interval ')'") {
      return make("+interval", {ex(c[2]), ex(c[5]), ex(c[6])});
    }
    if (s == "SUBDATE_SYM '(' expr ',' INTERVAL_SYM expr interval ')'" ||
        s == "DATE_SUB_INTERVAL '(' expr ',' INTERVAL_SYM expr interval ')'") {
      return make("-interval", {ex(c[2]), ex(c[5]), ex(c[6])});
    }
    if (s == "MOD_SYM '(' expr ',' expr ')'") return make("mod", {ex(c[2]), ex(c[4])});
    return *generic(n);
  }

  // TRIM(...): the item Lex_trim builds.  LTRIM(x) and RTRIM(x) are the
  // items TRIM(LEADING FROM x) and TRIM(TRAILING FROM x) build.
  Ir trim(uint32_t operands) {
    const uint32_t o = kids(operands)[0];
    const auto c = kids(o);
    if (is(o, "trim_operands_regular")) return make("trim", {ex(c[0])});
    const std::string_view k = name(c[0]);
    std::string kind = k == "LEADING" ? "leading" : k == "TRAILING" ? "trailing" : "both";
    if (is(c[0], "expr")) {  // r FROM x
      return make("trim", {leaf("both"), ex(c[0]), ex(c[2])});
    }
    if (c.size() == 3) {  // LEADING FROM x
      if (kind == "leading") return native_call("LTRIM", {ex(c[2])});
      if (kind == "trailing") return native_call("RTRIM", {ex(c[2])});
      return make("trim", {ex(c[2])});
    }
    return make("trim", {leaf(kind), ex(c[1]), ex(c[3])});
  }

  Ir generic_call(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    std::vector<Ir> args;
    auto add_udf_args = [&](uint32_t list_node) {
      for (const uint32_t u : list(list_node, "udf_expr")) {
        const auto k = kids(u);
        if (k.size() > 1 && !empty(k.back())) fail("unsupported", "an argument with an alias");
        args.push_back(ex(k[0]));
      }
    };
    if (s == "ident_cli_func '(' opt_udf_expr_list_or_join_operator ')' opt_object_member_access") {
      if (!empty(c[4])) fail("unsupported", "a member access");
      if (!empty(c[2])) {
        const auto k = kids(c[2]);
        if (k.size() != 1 || !is(k[0], "opt_udf_expr_list")) fail("unsupported", "(+)");
        add_udf_args(k[0]);
      }
      const std::string fname = ident(c[0]);
      if (auto x = native(upper(fname), args)) return std::move(*x);
      return stored_call("", fname, std::move(args));
    }
    if (s == "ident_cli '.' ident_cli '(' opt_expr_list_or_join_operator ')'") {
      if (!empty(c[4])) {
        for (const uint32_t e : list(c[4], "expr")) args.push_back(ex(e));
      }
      return stored_call(ident(c[0]), ident(c[2]), std::move(args));
    }
    return *generic(n);
  }

  Ir stored_call(const std::string &schema, const std::string &fname, std::vector<Ir> args) {
    if (!schema.empty() && !iequals(schema, m_catalog.database)) {
      if (iequals(schema, "mariadb_schema")) {
        if (auto x = native(upper(fname), args)) return std::move(*x);
      }
      return make("u:" + backtick_quote(lower(schema)) + "." + backtick_quote(lower(fname)), std::move(args));
    }
    for (const auto &f : m_catalog.functions) {
      if (iequals(f, fname)) return make("u:" + backtick_quote(lower(fname)), std::move(args));
    }
    fail("unknown-function", fname);
  }

  Ir sum_expr(uint32_t n) {
    const auto c = kids(n);
    std::vector<Ir> a{leaf(std::string(name(c[0])))};
    for (size_t i = 1; i < c.size(); ++i) {
      const std::string_view k = name(c[i]);
      if (k == "'('" || k == "')'" || k == "opt_all") continue;
      if (k == "'*'") {  // COUNT(*) is count(0)
        a.push_back(leaf("0"));
        continue;
      }
      if (k == "in_sum_expr") {
        a.push_back(ex(kids(c[i]).back()));
        continue;
      }
      if (k == "opt_gconcat_separator") {
        a.push_back(empty(c[i]) ? make("separator", {leaf(quote_string(","))})
                                : make("separator", {ex(kids(c[i])[1])}));
        continue;
      }
      if (k == "expr_list") {
        for (const uint32_t e : list(c[i], "expr")) a.push_back(ex(e));
        continue;
      }
      if (k == "opt_gorder_clause") {
        if (!empty(c[i])) a.push_back(order_list(kids(c[i])[2]));
        continue;
      }
      if (auto x = any(c[i])) a.push_back(std::move(*x));
    }
    return make("sum", std::move(a));
  }

  Ir window_func(uint32_t n) {
    const auto c = kids(n);
    Ir f = ex(c[0]);
    uint32_t spec = c[2];
    if (is(spec, "window_name")) {
      const std::string w = lower(ident(spec));
      spec = npos;
      for (auto it = m_scopes.rbegin(); it != m_scopes.rend() && spec == npos; ++it) {
        if (auto x = it->windows.find(w); x != it->windows.end()) spec = x->second;
      }
      if (spec == npos) fail("unsupported", "the window " + w);
    }
    return make("over", {f, window_spec(spec)});
  }

  Ir window_spec(uint32_t n) {
    // '(' opt_window_ref opt_window_partition_clause opt_window_order_clause
    //     opt_window_frame_clause ')'
    const auto c = kids(n);
    if (!empty(c[1])) fail("unsupported", "a window based on another");
    std::vector<Ir> a;
    a.push_back(empty(c[2]) ? leaf("") : make("partition", list_exprs(kids(c[2])[2])));
    a.push_back(empty(c[3]) ? leaf("") : order_list(kids(c[3])[2]));
    if (!empty(c[4])) a.push_back(*generic(c[4]));
    return make("window", std::move(a));
  }

  // ------------------------------------------------------------ order, group

  // order_list, gorder_list, group_list: (order_ident order_dir)...
  Ir order_list(uint32_t n) {
    std::vector<Ir> items;
    collect_order(n, &items);
    return make("order", std::move(items));
  }

  void collect_order(uint32_t n, std::vector<Ir> *items) {
    const auto c = kids(n);
    size_t i = 0;
    if (!c.empty() && (is(c[0], "order_list") || is(c[0], "gorder_list") || is(c[0], "group_list"))) {
      collect_order(c[0], items);
      i = 2;
    }
    Ir e = ex(kids(c[i])[0]);
    if (auto d = any(c[i + 1])) e = make("desc", {e});
    items->push_back(std::move(e));
  }

  std::vector<Ir> list_exprs(uint32_t n) {
    std::vector<Ir> out;
    collect_order(n, &out);
    return out;
  }

  // ------------------------------------------------------------ columns

  // A column reference: `t`.`c` in a query, `c` in an expression.
  Ir column(uint32_t n) {
    std::vector<std::string> parts;
    for (const uint32_t k : kids(n)) {
      if (is(k, "COLON_ORACLE_SYM")) fail("unsupported", "a :NEW or :OLD reference");
      if (!m_tree.is_token(k)) parts.push_back(ident(k));
    }
    std::string col = parts.back();
    const std::string qual = parts.size() >= 2 ? lower(parts[parts.size() - 2]) : "";
    if (parts.size() == 3 && !iequals(parts[0], m_catalog.database)) {
      fail("unsupported", "a column of another schema: " + std::string(text(n)));
    }
    return resolve(qual, col, std::string(text(n)));
  }

  Ir column_leaf(const std::string &visible, const std::string &col) const {
    Ir x = leaf(visible.empty() ? backtick_quote(lower(col)) : backtick_quote(visible) + "." + backtick_quote(lower(col)));
    x.column = true;
    return x;
  }

  static bool has_column(const Scope_table &t, const std::string &col) {
    return std::any_of(t.columns.begin(), t.columns.end(),
                       [&](const std::string &c) { return iequals(c, col); });
  }

  // `qual`: the lower-cased table qualifier, "" for none.
  Ir resolve(const std::string &qual, const std::string &col, const std::string &written) {
    for (auto s = m_scopes.rbegin(); s != m_scopes.rend(); ++s) {
      if (s->barrier) fail("unsupported", "a column in the ORDER BY of a set operation");
      if (s->expression) {
        if (!s->missing_table.empty()) {
          fail("unknown-table", "the columns of " + s->missing_table + " are not known, for " + written);
        }
        const Scope_table &t = s->tables[0];
        if (t.known && !has_column(t, col)) fail("unresolved-column", written);
        return column_leaf("", col);
      }
      if (!qual.empty()) {
        for (const auto &t : s->tables) {
          if (t.visible != qual) continue;
          if (t.known && !has_column(t, col)) fail("unresolved-column", written);
          return column_leaf(t.visible, col);
        }
        continue;
      }
      if (s->alias_clause && s->aliases.count(lower(col)) > 0) {
        fail("unsupported", "a select alias in GROUP BY, HAVING or ORDER BY: " + written);
      }
      std::vector<size_t> hits;
      bool unknown = false;
      for (size_t i = 0; i < s->tables.size(); ++i) {
        const auto &t = s->tables[i];
        if (!t.known) unknown = true;
        else if (has_column(t, col)) hits.push_back(i);
      }
      if (unknown) fail("unknown-table", "the columns of a table are not known, for " + written);
      if (hits.size() > 1) {
        if (auto c = s->coalesced.find(lower(col)); c != s->coalesced.end()) {
          return column_leaf(s->tables[c->second].visible, col);
        }
        fail("ambiguous-column", written);
      }
      if (hits.size() == 1) return column_leaf(s->tables[hits[0]].visible, col);
    }
    fail("unresolved-column", written);
  }

  // ------------------------------------------------------------ queries

  // query_expression: [with_clause] query_expression_no_with_clause
  Query_out query_expression(uint32_t n, bool names_matter, Cte *pending) {
    const auto c = kids(n);
    if (c.size() == 1) return no_with(c[0], names_matter, pending);
    return with(c[0], c[1], names_matter, pending);
  }

  Query_out with(uint32_t with_clause, uint32_t body, bool names_matter, Cte *pending) {
    const auto c = kids(with_clause);  // WITH opt_recursive with_list
    const bool recursive = !empty(c[1]);
    m_ctes.emplace_back();
    std::vector<Ir> parts{leaf(recursive ? "recursive" : "")};
    for (const uint32_t e : list(c[2], "with_list_element")) {
      // with_element_head with_column_list AS '(' query_expression ')' opt_cycle
      const auto k = kids(e);
      if (!empty(k.back())) fail("unsupported", "CYCLE");
      const std::vector<std::string> listed = name_list(k[1]);
      Cte cte{lower(ident(k[0])), listed, !listed.empty()};
      // A recursive CTE is in scope in its own query.
      if (recursive) m_ctes.back().push_back(cte);
      Query_out q = query_expression(k[4], listed.empty(), recursive ? &m_ctes.back().back() : nullptr);
      if (listed.empty()) {
        cte.columns = q.names;
        cte.known = q.names_known;
      }
      if (recursive) m_ctes.back().pop_back();
      m_ctes.back().push_back(cte);
      parts.push_back(make("cte", {leaf(backtick_quote(cte.name)), names_ir(listed), q.key}));
    }
    Query_out q = no_with(body, names_matter, pending);
    m_ctes.pop_back();
    parts.push_back(q.key);
    q.key = make("with", std::move(parts));
    return q;
  }

  // query_expression_no_with_clause, query_expression_body_ext(_parens)
  Query_out no_with(uint32_t n, bool names_matter, Cte *pending) {
    const auto c = kids(n);
    const std::string_view nm = name(n);
    if (nm == "query_expression_no_with_clause") return no_with(c[0], names_matter, pending);
    if (nm == "query_expression_body_ext_parens") return no_with(c[1], names_matter, pending);
    // query_expression_body_ext: body tail
    const uint32_t tail = empty(c[1]) ? npos : c[1];
    if (is(c[0], "query_expression_body_ext_parens")) {
      Query_out q = no_with(c[0], names_matter, pending);
      if (tail != npos) q.key = make("unit", {q.key, barrier_tail(tail)});
      return q;
    }
    return body(c[0], tail, names_matter, pending);
  }

  // query_expression_body: a query, or a set operation of queries.
  Query_out body(uint32_t n, uint32_t tail, bool names_matter, Cte *pending) {
    const auto c = kids(n);
    if (c.size() == 1) return simple(c[0], tail, names_matter);
    // body unit_type_decl query_primary
    Query_out left = is(c[0], "query_expression_body_ext_parens")
                         ? no_with(c[0], names_matter, pending)
                         : body(c[0], npos, names_matter, pending);
    if (pending != nullptr && !pending->known && left.names_known) {
      pending->columns = left.names;
      pending->known = true;
    }
    const auto u = kids(c[1]);  // UNION_SYM union_option
    std::string op = lower(std::string(name(u[0])));
    if (!empty(u[1]) && is(kids(u[1])[0], "ALL")) op += " all";
    const uint32_t p = kids(c[2])[0];
    Query_out right = is(p, "query_simple") ? simple(p, npos, false) : no_with(p, false, nullptr);
    Query_out q;
    q.key = make(op, {left.key, right.key});
    q.names = left.names;
    q.names_known = left.names_known;
    if (tail != npos) q.key = make("unit", {q.key, barrier_tail(tail)});
    return q;
  }

  Ir barrier_tail(uint32_t tail) {
    Scope s;
    s.barrier = true;
    m_scopes.push_back(s);
    Ir t = tail_ir(tail);
    m_scopes.pop_back();
    return t;
  }

  // ORDER BY and LIMIT.
  Ir tail_ir(uint32_t n) {
    std::vector<Ir> parts;
    collect_tail(n, &parts);
    return make("tail", std::move(parts));
  }

  void collect_tail(uint32_t n, std::vector<Ir> *parts) {
    if (m_tree.is_token(n) || empty(n)) return;
    const std::string_view nm = name(n);
    if (nm == "order_clause") {
      if (!m_scopes.empty()) m_scopes.back().alias_clause = true;
      parts->push_back(order_list(kids(n)[2]));
      if (!m_scopes.empty()) m_scopes.back().alias_clause = false;
      return;
    }
    if (nm == "limit_clause") {
      const auto c = kids(n);
      if (sig(n) != "LIMIT limit_options") {
        parts->push_back(*generic(n));
        return;
      }
      const auto o = kids(c[1]);
      if (o.size() == 1) {
        parts->push_back(make("limit", {limit_option(o[0])}));
      } else if (is(o[1], "','")) {
        parts->push_back(make("limit", {limit_option(o[2]), limit_option(o[0])}));
      } else {
        parts->push_back(make("limit", {limit_option(o[0]), limit_option(o[2])}));
      }
      return;
    }
    if (nm == "select_lock_type") {
      parts->push_back(*generic(n));
      return;
    }
    for (const uint32_t k : kids(n)) collect_tail(k, parts);
  }

  Ir limit_option(uint32_t n) {
    const auto c = kids(n);
    if (c.size() != 1 || !m_tree.is_token(c[0])) fail("unsupported", "a LIMIT that is not a number");
    return token(c[0]);
  }

  // query_simple: simple_table: query_specification | table_value_constructor
  Query_out simple(uint32_t n, uint32_t tail, bool names_matter) {
    const uint32_t t = kids(kids(n)[0])[0];
    if (is(t, "table_value_constructor")) {
      Query_out q;
      Scope s;
      m_scopes.push_back(s);
      q.key = *generic(t);
      if (tail != npos) q.key = make("unit", {q.key, tail_ir(tail)});
      m_scopes.pop_back();
      return q;
    }
    return specification(t, tail, names_matter);
  }

  // The output name of a select item, as the server names it (the alias,
  // else the column's name, else the item's text as written).
  std::string item_name(uint32_t expr_node, uint32_t alias) const {
    if (alias != npos && !empty(alias)) {
      const auto a = kids(alias);
      return ident(a.back());
    }
    // An item that has a name of its own (a column, a string, NULL), also
    // through unary + and grouping parentheses, which return the item.
    uint32_t x = expr_node;
    while (true) {
      auto k = kids(x);
      if (k.size() == 2 && is(x, "simple_expr") && is(k[0], "'+'")) {
        k = {k[1]};
      } else if (k.size() == 3 && is(x, "primary_base_expr") && is(k[1], "parenthesized_expr") &&
                 kids(k[1]).size() == 1) {
        k = kids(k[1]);
      }
      if (k.size() != 1 || m_tree.is_token(k[0])) break;
      x = k[0];
      if (is(x, "simple_ident")) {
        std::vector<uint32_t> ids;
        for (const uint32_t i : kids(x)) {
          if (!m_tree.is_token(i)) ids.push_back(i);
        }
        return ident(ids.back());
      }
      if (is(x, "literal")) {
        const auto l = kids(x);
        if (l.size() == 1 && is(l[0], "NULL_SYM")) return "NULL";
        if (l.size() == 1 && is(l[0], "text_literal") && kids(l[0]).size() == 1 &&
            is(kids(l[0])[0], "TEXT_STRING")) {
          return string_value(text(kids(l[0])[0]));
        }
        break;
      }
    }
    return std::string(text(expr_node));
  }

  static std::string valid_name(const std::string &name, size_t position) {
    const bool bad = name.empty() || std::isspace(static_cast<unsigned char>(name.back())) ||
                     char_count(name) > 64;
    return bad ? "Name_exp_" + std::to_string(position) : name;
  }

  Query_out specification(uint32_t n, uint32_t tail, bool names_matter) {
    // query_specification_start opt_from_clause opt_where_clause
    // opt_group_clause opt_having_clause opt_window_clause
    const auto c = kids(n);
    const auto start = kids(c[0]);  // SELECT_SYM opt_optimizer_hint select_options select_item_list
    if (!empty(start[1])) fail("unsupported", "an optimizer hint");
    m_scopes.emplace_back();
    // Named windows.
    if (c.size() > 5 && !empty(c[5])) {
      for (const uint32_t w : list(kids(c[5])[1], "window_def")) {
        const auto k = kids(w);
        m_scopes.back().windows[lower(ident(k[0]))] = k[2];
      }
    }
    std::vector<Ir> parts;
    // Options.
    std::vector<std::string> opts;
    for (uint32_t i = 0; i < m_tree.node(start[2]).token_count; ++i) {
      const auto &tok = m_tree.tokens()[m_tree.node(start[2]).first_token + i];
      const std::string s(sym_name(tok.symbol));
      if (s != "ALL") opts.push_back(s);
    }
    std::sort(opts.begin(), opts.end());
    std::vector<Ir> o;
    for (auto &s : opts) o.push_back(leaf(s));
    parts.push_back(make("options", std::move(o)));
    // FROM first: the items name its tables.
    Ir from = leaf("");
    if (!empty(c[1])) {
      const uint32_t list_node = kids(kids(c[1])[0])[1];  // FROM table_reference_list
      const auto l = kids(list_node);
      if (!is(l[0], "DUAL_SYM")) from = table_list(l[0]);
    }
    // Items.  Their explicit aliases are only read by GROUP BY, HAVING and
    // ORDER BY, which come after them.
    Query_out q;
    q.names_known = true;
    std::vector<Ir> items;
    auto add = [&](Ir key, std::string nm) {
      nm = valid_name(nm, items.size() + 1);
      q.names.push_back(nm);
      items.push_back(names_matter ? make("as", {std::move(key), leaf(backtick_quote(nm))}) : std::move(key));
    };
    for (const uint32_t e : collect(start[3], [&](uint32_t x) { return is(x, "select_item") || is(x, "'*'"); })) {
      if (is(e, "'*'")) {
        star("", &add);
        continue;
      }
      const auto k = kids(e);
      if (is(k[0], "select_sublist_qualified_asterisk")) {
        std::vector<std::string> ids;
        for (const uint32_t i : kids(k[0])) {
          if (!m_tree.is_token(i)) ids.push_back(ident(i));
        }
        if (ids.size() == 2 && !iequals(ids[0], m_catalog.database)) {
          fail("unsupported", "a table of another schema");
        }
        star(lower(ids.back()), &add);
        continue;
      }
      if (k.size() >= 2 && !empty(k.back())) {
        m_scopes.back().aliases.insert(lower(ident(kids(k.back()).back())));
      }
      add(ex(k[0]), item_name(k[0], k.size() > 1 ? k[1] : npos));
    }
    parts.push_back(make("items", std::move(items)));
    parts.push_back(make("from", {from}));
    // WHERE, GROUP BY, HAVING.
    if (!empty(c[2])) parts.push_back(make("where", {ex(kids(c[2]).back())}));
    if (!empty(c[3])) {
      // GROUP_SYM BY group_list olap_opt
      const auto g = kids(c[3]);
      m_scopes.back().alias_clause = true;
      std::vector<Ir> group{order_list(g[2])};
      if (!empty(g[3])) group.push_back(*generic(g[3]));
      m_scopes.back().alias_clause = false;
      parts.push_back(make("group", std::move(group)));
    }
    if (!empty(c[4])) {
      m_scopes.back().alias_clause = true;
      parts.push_back(make("having", {ex(kids(c[4]).back())}));
      m_scopes.back().alias_clause = false;
    }
    if (tail != npos) parts.push_back(tail_ir(tail));
    m_scopes.pop_back();
    q.key = make("select", std::move(parts));
    return q;
  }

  template <typename Add>
  void star(const std::string &qualifier, Add *add) {
    Scope &s = m_scopes.back();
    if (s.no_star) fail("unsupported", "* over a RIGHT JOIN, USING or NATURAL join");
    bool any_table = false;
    for (const auto &t : s.tables) {
      if (!qualifier.empty() && t.visible != qualifier) continue;
      any_table = true;
      if (!t.known) fail("unknown-table", "* over a table whose columns are not known");
      for (const auto &col : t.columns) (*add)(column_leaf(t.visible, col), col);
    }
    if (!any_table) fail(qualifier.empty() ? "unsupported" : "unresolved-column", qualifier + ".*");
  }

  // ------------------------------------------------------------ tables

  // table_ident: the key of the name and the name, lower-cased.
  std::pair<Ir, std::string> table_name_ir(uint32_t n) const {
    std::vector<std::string> ids;
    for (const uint32_t k : kids(n)) {
      if (!m_tree.is_token(k)) ids.push_back(ident(k));
    }
    const std::string name = lower(ids.back());
    if (ids.size() == 2 && !iequals(ids[0], m_catalog.database)) {
      return {leaf(backtick_quote(lower(ids[0])) + "." + backtick_quote(name)), ""};
    }
    return {leaf(backtick_quote(name)), name};
  }

  // join_table_list: derived_table_list: esc_table_ref, ...  (a, b is a JOIN b)
  Ir table_list(uint32_t n) {
    std::vector<uint32_t> refs = list(n, "esc_table_ref");
    Ir out = esc_table_ref(refs[0]);
    for (size_t i = 1; i < refs.size(); ++i) {
      out = make("join", {leaf("inner"), out, esc_table_ref(refs[i])});
    }
    return out;
  }

  Ir esc_table_ref(uint32_t n) {
    const auto c = kids(n);
    return table_ref(c.size() == 1 ? c[0] : c[2]);
  }

  Ir table_ref(uint32_t n) {
    const auto c = kids(n);
    if (is(n, "table_ref")) return table_ref(c[0]);
    if (is(n, "join_table")) return join(n);
    if (is(n, "table_factor")) return table_ref(c[0]);
    if (is(n, "table_primary_ident_opt_parens") || is(n, "table_primary_derived_opt_parens") ||
        is(n, "join_table_parens") || is(n, "table_reference_list_parens")) {
      return table_ref(c.size() == 1 ? c[0] : c[1]);
    }
    if (is(n, "nested_table_reference_list")) {
      Ir left = table_ref(c[0]);
      return make("join", {leaf("inner"), left, table_ref(c[2])});
    }
    if (is(n, "table_primary_ident")) return base_table(n);
    if (is(n, "table_primary_derived")) return derived_table(n);
    fail("unsupported", std::string(text(n)));
  }

  Ir base_table(uint32_t n) {
    // table_ident opt_use_partition opt_for_system_time_clause
    // opt_table_alias_clause opt_key_definition
    const auto c = kids(n);
    auto [key, tname] = table_name_ir(c[0]);
    std::string alias;
    if (!empty(c[3])) alias = lower(ident(kids(kids(c[3])[0]).back()));
    if (alias == tname) alias.clear();  // FROM t AS t is stored as FROM t
    Scope_table st;
    st.visible = alias.empty() ? (tname.empty() ? lower(ident(kids(c[0]).back())) : tname) : alias;
    if (!tname.empty()) fill_columns(tname, &st);
    m_scopes.back().tables.push_back(st);
    std::vector<Ir> parts{key, leaf(alias.empty() ? "" : backtick_quote(alias))};
    for (size_t i = 1; i < c.size(); ++i) {
      if (i == 3) continue;
      if (auto x = any(c[i])) parts.push_back(std::move(*x));
    }
    return make("table", std::move(parts));
  }

  void fill_columns(const std::string &tname, Scope_table *st) {
    for (auto level = m_ctes.rbegin(); level != m_ctes.rend(); ++level) {
      for (const auto &cte : *level) {
        if (cte.name == tname) {
          st->columns = cte.columns;
          st->known = cte.known;
          return;
        }
      }
    }
    for (const auto &t : m_catalog.tables) {
      if (iequals(t.name, tname)) {
        for (const auto &col : t.columns) st->columns.push_back(col.name);
        st->known = true;
        return;
      }
    }
    for (const auto &v : m_catalog.views) {
      if (!iequals(v.name, tname)) continue;
      if (!v.columns.empty()) {
        st->columns = v.columns;
        st->known = true;
      } else if (auto names = view_names(v)) {
        st->columns = *names;
        st->known = true;
      }
      return;
    }
  }

  std::optional<std::vector<std::string>> view_names(const Canonical_view &v);

  Ir derived_table(uint32_t n) {
    // subquery opt_for_system_time_clause table_alias_clause derived_column_list
    const auto c = kids(n);
    const std::vector<std::string> listed = name_list(c[3]);
    // The derived table sees the queries around this one, not its siblings.
    Scope saved = std::move(m_scopes.back());
    m_scopes.pop_back();
    Query_out q = subquery(c[0], listed.empty());
    m_scopes.push_back(std::move(saved));
    const std::string alias = lower(ident(kids(c[2]).back()));
    Scope_table st;
    st.visible = alias;
    st.columns = listed.empty() ? q.names : listed;
    st.known = !listed.empty() || q.names_known;
    m_scopes.back().tables.push_back(st);
    std::vector<Ir> parts{q.key, leaf(backtick_quote(alias)), names_ir(listed)};
    if (auto x = any(c[1])) parts.push_back(std::move(*x));
    return make("derived", std::move(parts));
  }

  // subquery: query_expression_body_ext_parens | '(' with_clause
  // query_expression_no_with_clause ')'
  Query_out subquery(uint32_t n, bool names_matter) {
    const auto c = kids(n);
    if (c.size() == 1) return no_with(c[0], names_matter, nullptr);
    return with(c[1], c[2], names_matter, nullptr);
  }

  // EXISTS (subselect): the server adds LIMIT 1, which changes nothing.
  Ir exists_subselect(uint32_t n) {
    Query_out q = query_expression(kids(n)[0], false, nullptr);
    drop_limit_one(&q.key);
    return q.key;
  }

  static void drop_limit_one(Ir *key) {
    if (!is_op(*key, "select")) return;
    for (auto it = key->args.begin(); it != key->args.end(); ++it) {
      if (!is_op(*it, "tail")) continue;
      auto &t = it->args;
      t.erase(std::remove_if(t.begin(), t.end(),
                             [](const Ir &x) {
                               return is_op(x, "limit") && x.args.size() == 1 &&
                                      !x.args[0].call && x.args[0].op == "1";
                             }),
              t.end());
      if (t.empty()) key->args.erase(it);
      return;
    }
  }

  Ir join(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    const size_t s0 = m_scopes.back().tables.size();
    auto kind_of = [&](uint32_t normal_join) -> const char * {
      const auto k = kids(normal_join);
      return is(k[0], "inner_join") && is(kids(k[0])[0], "STRAIGHT_JOIN") ? "straight" : "inner";
    };
    if (s == "table_ref normal_join table_ref" || s == "table_ref normal_join table_ref ON expr" ||
        s == "table_ref LEFT opt_outer JOIN_SYM table_ref ON search_condition" ||
        s == "table_ref RIGHT opt_outer JOIN_SYM table_ref ON expr") {
      const bool outer = !is(c[1], "normal_join");  // LEFT or RIGHT
      Ir a = table_ref(c[0]);
      Ir b = table_ref(c[outer ? 4 : 2]);
      if (is(c[1], "RIGHT")) {  // a RIGHT JOIN b is stored as b LEFT JOIN a.
        std::swap(a, b);
        m_scopes.back().no_star = true;
      }
      std::vector<Ir> parts{leaf(outer ? "left" : kind_of(c[1])), std::move(a), std::move(b)};
      if (s.ends_with(" ON expr") || s.ends_with(" ON search_condition")) {
        parts.push_back(make("on", {ex(c.back())}));
      }
      return make("join", std::move(parts));
    }
    const bool natural = s.find("NATURAL") != std::string::npos;
    const bool uses = s.find("USING") != std::string::npos;
    const bool right = s.find("RIGHT") != std::string::npos;
    if ((natural || uses) && !right) {
      const bool left = s.find("LEFT") != std::string::npos;
      std::string kind = left ? "left" : "inner";
      if (!left && !natural) kind = kind_of(c[1]);
      Ir a = table_ref(c[0]);
      const size_t s1 = m_scopes.back().tables.size();
      Ir b = table_ref(natural ? c.back() : c[left ? 4 : 2]);
      Scope &sc = m_scopes.back();
      if (s1 - s0 != 1 || sc.tables.size() - s1 != 1) {
        fail("unsupported", "USING or NATURAL over a nested join");
      }
      const Scope_table &ta = sc.tables[s0];
      const Scope_table &tb = sc.tables[s1];
      if (!ta.known || !tb.known) fail("unknown-table", "USING or NATURAL over a table whose columns are not known");
      std::vector<std::string> cols;
      if (natural) {
        for (const auto &col : ta.columns) {
          if (has_column(tb, col)) cols.push_back(col);
        }
      } else {
        for (const uint32_t id : list(c[c.size() - 2], "ident")) cols.push_back(ident(id));
        for (const auto &col : cols) {
          if (!has_column(ta, col) || !has_column(tb, col)) fail("unresolved-column", col);
        }
      }
      sc.no_star = true;
      std::vector<Ir> on;
      for (const auto &col : cols) {
        sc.coalesced[lower(col)] = s0;
        on.push_back(make("=", {column_leaf(ta.visible, col), column_leaf(tb.visible, col)}));
      }
      if (on.empty()) return make("join", {leaf(kind), a, b});
      Ir cond = on.size() == 1 ? on[0] : make("and", on);
      return make("join", {leaf(kind), a, b, make("on", {cond})});
    }
    fail("unsupported", std::string(text(n)));
  }

  // ------------------------------------------------------------ partitioning

  // The column names of a partitioning field list, lower-cased, each one
  // the table's.
  std::vector<std::string> field_names(uint32_t n) {
    std::vector<std::string> out;
    for (const uint32_t x : collect(n, [&](uint32_t x) { return is(x, "ident"); })) {
      std::string col = lower(ident(x));
      resolve("", col, col);
      out.push_back(std::move(col));
    }
    return out;
  }

  // [LINEAR] HASH part_func.
  Ir hash(bool linear, uint32_t part_func) {
    return make(linear ? "linear hash" : "hash", {ex(kids(part_func)[1])});
  }

  // [LINEAR] KEY opt_key_algo ( fields ).
  Ir key(bool linear, uint32_t algorithm, uint32_t fields) {
    return make(linear ? "linear key" : "key", {key_algorithm(algorithm), names_ir(field_names(fields))});
  }

  // A real_ulong_num / ulonglong_num.
  unsigned long long count(uint32_t n) const {
    const std::string t(text(n));
    if (t.empty() || t.size() > 19 || t.find_first_not_of("0123456789") != std::string::npos) {
      fail("unsupported", "a count the key does not read: " + t);
    }
    return std::stoull(t);
  }

  // opt_key_algo: ALGORITHM = 2 and MYSQL55 are the default, written as
  // nothing; 1 is MYSQL51.
  Ir key_algorithm(uint32_t n) const {
    const auto c = kids(n);
    if (c.empty()) return leaf("default");
    std::string a = upper(text(c[2]));
    if (a == "1") a = "MYSQL51";
    if (a == "2" || a == "MYSQL55") a = "default";
    return leaf(a);
  }

  Ir part_type(uint32_t n) {
    const auto c = kids(n);
    const std::string s = sig(n);
    if (s == "opt_linear KEY_SYM opt_key_algo '(' part_field_list ')'") return key(!empty(c[0]), c[2], c[4]);
    if (s == "opt_linear HASH_SYM part_func") return hash(!empty(c[0]), c[2]);
    const std::string kind = is(c[0], "RANGE_SYM") ? "range" : "list";
    if (s == "RANGE_SYM part_func" || s == "LIST_SYM part_func") {
      return make(kind, {ex(kids(c[1])[1])});
    }
    if (s == "RANGE_SYM part_column_list" || s == "LIST_SYM part_column_list") {
      const auto pc = kids(c[1]);  // COLUMNS ( part_field_list ) opt_part_interval
      if (!empty(pc[4])) fail("unsupported", "RANGE COLUMNS ... INTERVAL");
      m_part_columns = field_names(pc[2]);
      return make(kind + " columns", {names_ir(m_part_columns)});
    }
    if (s == "SYSTEM_TIME_SYM opt_versioning_rotation") return system_time(c[1]);
    fail("unsupported", std::string(text(n)));
  }

  // SYSTEM_TIME [INTERVAL n unit STARTS t | LIMIT n] [AUTO]: the server
  // writes WEEK as 7 DAY, QUARTER as 3 MONTH and STARTS as a TIMESTAMP;
  // without STARTS it takes the time of the CREATE, which no key knows.
  Ir system_time(uint32_t n) {
    const auto c = kids(n);
    if (c.empty()) return make("system_time", {});
    const bool automatic = !empty(c.back());
    if (is(c[0], "LIMIT")) {
      return make("system_time", {make("limit", {leaf(std::to_string(count(c[1])))}),
                                  leaf(automatic ? "auto" : "")});
    }
    // INTERVAL expr interval opt_versioning_interval_start opt_vers_auto_part
    const Ir v = ex(c[1]);
    if (v.call || v.op.empty() || v.op.find_first_not_of("0123456789") != std::string::npos) {
      fail("unsupported", "an INTERVAL that is not a number: " + std::string(text(c[1])));
    }
    static const std::map<std::string, std::pair<std::string, int>> units = {
        {"year", {"year", 1}},     {"quarter", {"month", 3}}, {"month", {"month", 1}},
        {"week", {"day", 7}},      {"day", {"day", 1}},       {"hour", {"hour", 1}},
        {"minute", {"minute", 1}}, {"second", {"second", 1}}};
    const auto u = units.find(lower(text(c[2])));
    if (u == units.end()) fail("unsupported", "an INTERVAL unit: " + std::string(text(c[2])));
    if (v.op.size() > 15) fail("unsupported", "an INTERVAL this long");
    const std::string step = std::to_string(std::stoull(v.op) * static_cast<unsigned long long>(u->second.second));
    if (empty(c[3])) fail("unsupported", "SYSTEM_TIME INTERVAL without STARTS: the server takes the time of the CREATE");
    const Ir start = ex(kids(c[3])[1]);
    const auto d = date_of(start);
    if (!d) fail("unsupported", "a STARTS the key does not read: " + std::string(text(c[3])));
    return make("system_time", {make("interval", {leaf(step), leaf(u->second.first)}),
                                make("starts", {leaf(datetime_text(*d))}), leaf(automatic ? "auto" : "")});
  }

  // A date or datetime literal: '2020-01-01', DATE'2020-01-01',
  // TIMESTAMP'2020-01-01 00:00:00'.  A TIME literal is no date (the server
  // takes today's date for it), nor a DATE literal with a time.
  static std::optional<Datetime> date_of(const Ir &x) {
    if (x.call || x.column) return std::nullopt;
    std::string_view s = x.op;
    bool date_only = false;
    if (s.starts_with("DATE_SYM")) {
      s.remove_prefix(std::string_view("DATE_SYM").size());
      date_only = true;
    } else if (s.starts_with("TIMESTAMP")) {
      s.remove_prefix(std::string_view("TIMESTAMP").size());
    }
    if (s.size() < 2 || s.front() != '\'' || s.back() != '\'') return std::nullopt;
    s = s.substr(1, s.size() - 2);
    if (s.find('\\') != std::string_view::npos) return std::nullopt;
    if (date_only && s.find(' ') != std::string_view::npos) return std::nullopt;
    return parse_datetime(s);
  }

  // The integer the server computes for a RANGE or LIST value (it writes
  // that number back): integers, + - * DIV, and TO_DAYS, TO_SECONDS, YEAR,
  // MONTH, DAY of a date literal.  Anything else, and a value past 2^62
  // either way, has no key.
  long long value_of(const Ir &x, uint32_t at) const {
    auto refuse = [&]() -> long long {
      fail("unsupported", "a partition value the key cannot compute: " + std::string(text(at)));
    };
    constexpr long long lim = 1LL << 62;
    auto checked = [&](long long v) { return v < -lim || v > lim ? refuse() : v; };
    if (!x.call) {
      if (x.column || x.op.empty() || x.op.size() > 18 ||
          x.op.find_first_not_of("0123456789") != std::string::npos) {
        return refuse();
      }
      return checked(std::stoll(x.op));
    }
    if (x.op == "neg" && x.args.size() == 1) return -value_of(x.args[0], at);
    if (x.args.size() == 2 && (x.op == "+" || x.op == "-" || x.op == "*" || x.op == "div")) {
      const long long a = value_of(x.args[0], at);
      const long long b = value_of(x.args[1], at);
      if (x.op == "+") return checked(a + b);
      if (x.op == "-") return checked(a - b);
      if (x.op == "*") {
        if (a != 0 && (b > lim / (a < 0 ? -a : a) || b < -lim / (a < 0 ? -a : a))) return refuse();
        return checked(a * b);
      }
      return b == 0 ? refuse() : a / b;
    }
    const Ir *arg = nullptr;
    std::string fn;
    if (x.op == "f:Item_func_to_days" || x.op == "f:Item_func_to_seconds") {
      if (x.args.size() == 1) arg = &x.args[0];
      fn = x.op;
    } else if (x.op == "g:function_call_keyword" && x.args.size() == 4) {
      arg = &x.args[2];
      fn = x.args[0].op;
    }
    if (arg == nullptr) return refuse();
    const auto d = date_of(*arg);
    if (!d) return refuse();
    if (fn == "f:Item_func_to_days") return to_days(*d);
    if (fn == "f:Item_func_to_seconds") {
      return to_days(*d) * 86400 + d->hour * 3600 + d->minute * 60 + d->second;
    }
    if (fn == "YEAR_SYM") return d->year;
    if (fn == "MONTH_SYM") return d->month;
    if (fn == "DAY_SYM") return d->day;
    return refuse();
  }

  // A value of RANGE or LIST (without COLUMNS): NULL or the number.
  Ir part_value(uint32_t expr_item) {
    const auto c = kids(expr_item);
    if (is(c[0], "MAXVALUE_SYM")) fail("unsupported", "MAXVALUE in a value list");
    const Ir x = ex(c[0]);
    if (!x.call && x.op == "NULL") return x;
    return leaf(std::to_string(value_of(x, c[0])));
  }

  // A value of RANGE COLUMNS or LIST COLUMNS for the column at `index`:
  // the server writes an integer column's value as a number and any other
  // column's as the value's string.
  Ir column_value(uint32_t expr_item, size_t index) {
    const auto c = kids(expr_item);
    if (is(c[0], "MAXVALUE_SYM")) return leaf("MAXVALUE");
    const Ir x = ex(c[0]);
    if (x.call || x.column) {
      if (is_op(x, "neg") && x.args.size() == 1 && !x.args[0].call && integral_column(index)) {
        return leaf(std::to_string(value_of(x, c[0])));
      }
      fail("unsupported", "a COLUMNS value that is not a literal: " + std::string(text(c[0])));
    }
    const std::string &v = x.op;
    if (v == "NULL") return x;
    if (v.starts_with("'")) return x;  // a string: its value
    if (v.find_first_not_of("0123456789") == std::string::npos && !v.empty()) {
      if (integral_column(index)) return x;
      if (column_type(index).empty()) {
        fail("unsupported", "a number for a COLUMNS value needs the column's column_type");
      }
      return leaf(quote_string(v));  // a number for a string or temporal column
    }
    fail("unsupported", "a COLUMNS value the key does not read: " + std::string(text(c[0])));
  }

  std::string column_type(size_t index) const {
    if (m_part_table == nullptr || index >= m_part_columns.size()) return {};
    const Canonical_column *col = find_column(*m_part_table, m_part_columns[index]);
    return col == nullptr ? std::string() : lower(col->column_type);
  }

  bool integral_column(size_t index) const { return is_integral_type(column_type(index)); }

  // The values of one part_value_item, ( a, b, ... ), one for each COLUMNS
  // column; `clause` names it in the refusal.
  std::vector<Ir> column_row(uint32_t part_value_item, const char *clause) {
    const auto items = list(part_value_item, "part_value_expr_item");
    if (items.size() != m_part_columns.size()) {
      fail("unsupported", std::string(clause) + " with a value count other than the columns'");
    }
    std::vector<Ir> row;
    for (size_t i = 0; i < items.size(); ++i) row.push_back(column_value(items[i], i));
    return row;
  }

  // VALUES LESS THAN / VALUES IN / CURRENT / HISTORY / DEFAULT.
  Ir part_values(uint32_t n) {
    const auto c = kids(n);
    if (c.empty()) return leaf("");
    const std::string_view first = name(c[0]);
    if (first == "CURRENT_SYM") return leaf("current");
    if (first == "HISTORY_SYM") return leaf("history");
    if (first == "DEFAULT") return leaf("default");
    const bool columns = !m_part_columns.empty();
    if (first == "VALUES_LESS_SYM") {
      const uint32_t m = c[2];  // part_func_max
      const auto mc = kids(m);
      if (is(mc[0], "MAXVALUE_SYM")) {
        if (columns) fail("unsupported", "MAXVALUE without parentheses for COLUMNS");
        return make("less than", {leaf("MAXVALUE")});
      }
      if (columns) return make("less than", column_row(mc[0], "VALUES LESS THAN"));
      const auto items = list(mc[0], "part_value_expr_item");
      if (items.size() != 1) fail("unsupported", "VALUES LESS THAN with more than one value");
      Ir x = part_value(items[0]);
      if (!x.call && x.op == "NULL") fail("unsupported", "VALUES LESS THAN (NULL)");
      return make("less than", {std::move(x)});
    }
    // VALUES IN part_values_in: part_value_item | ( part_value_list )
    const auto in = kids(c[1]);
    std::vector<uint32_t> tuples;
    if (in.size() == 1) {
      tuples.push_back(in[0]);
    } else {
      tuples = list(in[1], "part_value_item");
    }
    std::vector<Ir> v;
    if (!columns) {
      // The server writes NULL first, the rest as written.
      bool null = false;
      for (const uint32_t t : tuples) {
        for (const uint32_t e : list(t, "part_value_expr_item")) {
          Ir x = part_value(e);
          if (!x.call && x.op == "NULL") {
            null = true;
          } else {
            v.push_back(std::move(x));
          }
        }
      }
      if (null) v.insert(v.begin(), leaf("NULL"));
      return make("in", std::move(v));
    }
    if (m_part_columns.size() == 1) {  // ('a', 'b') and (('a'), ('b')) alike
      for (const uint32_t t : tuples) {
        for (const uint32_t e : list(t, "part_value_expr_item")) v.push_back(column_value(e, 0));
      }
      return make("in", std::move(v));
    }
    for (const uint32_t t : tuples) v.push_back(make("row", column_row(t, "VALUES IN")));
    return make("in", std::move(v));
  }

  // A partition's or subpartition's options, by name, the last of a name
  // winning.  The server writes ENGINE for each partition, the table's (all
  // must be the same), and drops TABLESPACE and a MAX_ROWS or MIN_ROWS of 0.
  void part_options(uint32_t n, std::map<std::string, Ir> *out) {
    for (const uint32_t o : collect(n, [&](uint32_t x) {
           return is(x, "server_part_option") || is(x, "engine_defined_option");
         })) {
      if (is(o, "engine_defined_option")) {
        fail("unsupported", "an engine-defined partition option: " + std::string(text(o)));
      }
      const auto c = kids(o);
      const std::string_view first = name(c[0]);
      if (first == "TABLESPACE" || is(c[1], "ENGINE_SYM") || first == "ENGINE_SYM") continue;
      if (first == "DATA_SYM" || first == "INDEX_SYM") {
        fail("unsupported", "a partition's DATA or INDEX DIRECTORY");
      }
      const uint32_t v = c.back();
      if (first == "COMMENT_SYM") {
        (*out)["comment"] = leaf(quote_string(string_value(text(v))));
        continue;
      }
      const unsigned long long number = count(v);
      std::string option = lower(text(c[0]));
      if (number == 0 && option != "nodegroup") {
        out->erase(option);
      } else {
        (*out)[option] = leaf(std::to_string(number));
      }
    }
  }

  static Ir options_ir(std::map<std::string, Ir> options) {
    std::vector<Ir> v;
    for (auto &[k, x] : options) v.push_back(make(k, {std::move(x)}));
    return make("options", std::move(v));
  }

  Ir part_definition(uint32_t n) {
    std::string pname;
    Ir values = leaf("");
    std::map<std::string, Ir> options;
    std::vector<Ir> subs;
    for (const uint32_t k : kids(n)) {
      const std::string_view nm = name(k);
      if (nm == "part_name") pname = lower(ident(k));
      if (nm == "opt_part_values") values = part_values(k);
      if (nm == "opt_part_options") part_options(k, &options);
      if (nm == "opt_sub_partition" && !empty(k)) {
        for (const uint32_t s : list(kids(k)[1], "sub_part_definition")) {
          const auto sc = kids(s);  // SUBPARTITION sub_name opt_subpart_options
          std::map<std::string, Ir> so;
          part_options(sc[2], &so);
          subs.push_back(make("subpartition", {leaf(backtick_quote(lower(ident(sc[1])))), options_ir(std::move(so))}));
        }
      }
    }
    // With its subpartitions listed, the server writes a partition's options
    // on none of them.
    if (!subs.empty() && !options.empty()) {
      fail("unsupported", "options of a partition whose subpartitions are listed");
    }
    std::vector<Ir> out{leaf(backtick_quote(pname)), values, options_ir(std::move(options))};
    if (!subs.empty()) out.push_back(make("subpartitions", std::move(subs)));
    return make("partition", std::move(out));
  }

  Context &m_context;
  const Canonical_catalog &m_catalog;
  std::string_view m_sql;
  const Syntax_tree &m_tree;
  int m_depth;
  int m_nesting = 0;
  std::vector<Scope> m_scopes;
  std::vector<std::vector<Cte>> m_ctes;
  // partitioning(): the table and the COLUMNS list of its partitioning.
  const Canonical_table *m_part_table = nullptr;
  std::vector<std::string> m_part_columns;
};

// ---------------------------------------------------------------- parsing

constexpr std::string_view k_view_prefix = "CREATE VIEW mdbls_canonical AS ";
constexpr std::string_view k_expr_prefix = "SELECT ";
constexpr std::string_view k_table_prefix = "CREATE TABLE mdbls_canonical (mdbls_canonical INT) ";

struct Parsed {
  std::string sql;
  Syntax_tree tree;
  uint32_t at = npos;  // the node the caller asked for
};

// Parses `prefix` + `text` as one statement; fails unless the parser takes
// all of it.
Parsed parse(std::string_view prefix, std::string_view text, const Context &context) {
  Parsed p;
  p.sql = std::string(prefix) + std::string(text);
  mdbp_parser *parser = context.cache.get(context.options.sql_mode, context.options.version_id, true);
  if (parser == nullptr) fail("unsupported", "the sql_mode or version is not supported");
  mdbp_result r;
  const mdbp_status st = mdbp_parse_sql(parser, p.sql.data(), p.sql.size(), &r);
  if (st != MDBP_OK || !r.accepted || r.tokens == nullptr) fail("syntax-error", "the text does not parse");
  static const int semicolon = grammar::symbol("';'");
  for (size_t i = 0; i < r.ntokens; ++i) {
    if (mdbp_grammar_token_symbol(r.tokens[i].token_number) == semicolon) {
      fail("syntax-error", "more than one statement");
    }
  }
  p.tree = Syntax_tree::build(parser, r, 0);
  if (p.tree.empty() || p.tree.roots().size() != 1) fail("syntax-error", "the text does not parse");
  return p;
}

// A query, parsed as a view's: `at` is its view_select.
Parsed parse_query(std::string_view text, const Context &context) {
  Parsed p = parse(k_view_prefix, text, context);
  p.at = p.tree.find(p.tree.roots()[0], grammar::symbol("view_select"));
  if (p.at == npos) fail("syntax-error", "not a query");
  return p;
}

// A PARTITION BY clause as the outline has it, parsed after a table (the
// lexer reads a /*!50100 ... */ around it as the server does): `at` is its
// `partition` node.
Parsed parse_partitioning(std::string_view text, const Context &context) {
  Parsed p = parse(k_table_prefix, text, context);
  const uint32_t root = p.tree.roots()[0];
  const uint32_t part = p.tree.find(root, grammar::symbol("partitioning"));
  if (part == npos) fail("syntax-error", "not a PARTITION BY clause");
  // Nothing but the end of the input after it (a */ is no token).
  const auto &node = p.tree.node(part);
  static const int end_of_input = grammar::symbol("END_OF_INPUT");
  for (size_t i = node.first_token + node.token_count; i < p.tree.tokens().size(); ++i) {
    if (p.tree.tokens()[i].symbol != end_of_input) fail("syntax-error", "not a PARTITION BY clause");
  }
  // Only blanks and comments between the table and the clause.
  const uint32_t create_body = p.tree.find(root, grammar::symbol("create_body"));
  if (create_body == npos || p.tree.find(create_body, grammar::symbol("create_table_options")) != npos) {
    fail("syntax-error", "not a PARTITION BY clause");
  }
  p.at = p.tree.child(part, grammar::symbol("partition"));
  return p;
}

std::optional<std::vector<std::string>> Canon::view_names(const Canonical_view &v) {
  if (m_depth > 8) return std::nullopt;
  auto [it, added] = m_context.view_names.try_emplace({lower(v.name), m_depth});
  if (!added) return it->second;
  try {
    Parsed p = parse_query(v.definition, m_context);
    Canon c(m_context, p.sql, p.tree, m_depth + 1);
    Query_out q = c.view(p.at, std::nullopt);
    if (q.names_known) it->second = std::move(q.names);
  } catch (const Fail &) {
  }
  return it->second;
}

[[noreturn]] void not_plain(const std::string &literal) {
  fail("unsupported", "a literal DEFAULT the server stores in the column's own form: " + literal);
}

// A DEFAULT that is a lone literal is stored as the column's value, in the
// column's type: DOUBLE DEFAULT 1.0 is DEFAULT 1, BIT(1) DEFAULT 0 is
// DEFAULT b'0', BOOLEAN DEFAULT TRUE is DEFAULT 1.  The key is that value,
// for the types where it is plain; otherwise there is no key.
std::optional<std::string> default_literal_key(const Ir &x, const Canonical_table *table,
                                               const std::string &column) {
  // A number, possibly negated, or a string, or NULL.
  const Ir *v = &x;
  bool negative = false;
  if (is_op(x, "neg") && x.args.size() == 1) {
    v = &x.args[0];
    negative = true;
  }
  if (v->call || v->column) return std::nullopt;
  const std::string &lit = v->op;
  const bool is_string = lit.starts_with("'");
  const bool is_hex = lit.starts_with("0x");
  const bool is_number = !lit.empty() && (std::isdigit(static_cast<unsigned char>(lit[0])) != 0) && !is_hex;
  if (lit == "NULL" && !negative) return "default:NULL";
  if (!is_string && !is_hex && !is_number) return std::nullopt;
  if (table == nullptr) fail("unsupported", "a literal DEFAULT needs the column's table");
  const Canonical_column *col = find_column(*table, column);
  if (col == nullptr || col->column_type.empty()) {
    fail("unsupported", "a literal DEFAULT needs the column's column_type");
  }
  const std::string type = lower(col->column_type);
  auto starts = [&](std::string_view p) { return type.starts_with(p); };
  // The numeric value of a number literal, as a decimal without needless zeros.
  auto decimal = [&](std::string s) {
    if (s.find_first_of("eE") != std::string::npos) not_plain(lit);
    if (s.find('.') != std::string::npos) {
      while (s.back() == '0') s.pop_back();
      if (s.back() == '.') s.pop_back();
    }
    size_t i = 0;
    while (i + 1 < s.size() && s[i] == '0' && s[i + 1] != '.') ++i;
    s = s.substr(i);
    if (s == "0") negative = false;
    return (negative ? "-" : "") + s;
  };
  const bool integral = is_integral_type(type);
  if (integral || starts("float") || starts("double") || starts("decimal") || starts("real")) {
    std::string number = lit;
    if (is_string) {  // INT DEFAULT '5' is DEFAULT 5
      number = lit.substr(1, lit.size() - 2);
      if (number.empty() || number.find_first_not_of("0123456789.") != std::string::npos ||
          number.front() == '.' || std::count(number.begin(), number.end(), '.') > 1) {
        not_plain(lit);
      }
    } else if (!is_number) {
      not_plain(lit);
    }
    const std::string d = decimal(number);
    if (integral && d.find('.') != std::string::npos) not_plain(lit);  // the server rounds it
    return "default:" + d;
  }
  if (starts("bit")) {
    if (negative) not_plain(lit);
    unsigned long long value = 0;
    if (is_hex) {
      if (lit.size() > 18) not_plain(lit);
      value = std::stoull(lit.substr(2), nullptr, 16);
    } else if (is_number && lit.find_first_not_of("0123456789") == std::string::npos) {
      if (lit.size() > 18) not_plain(lit);
      value = std::stoull(lit);
    } else {
      not_plain(lit);
    }
    return "default:bit:" + std::to_string(value);
  }
  if (starts("char") || starts("varchar") || starts("tinytext") || starts("text") ||
      starts("mediumtext") || starts("longtext")) {
    if (!is_string) not_plain(lit);
    return "default:" + lit;
  }
  not_plain(lit);
}

// A key's start: its kind's letter and the format, "q1:".
std::string key_prefix(char kind) { return kind + std::to_string(k_canonical_format) + ":"; }

const Canonical_table *find_table(const Canonical_catalog &catalog, std::string_view name) {
  for (const auto &t : catalog.tables) {
    if (iequals(t.name, name)) return &t;
  }
  return nullptr;
}

}  // namespace

Canonical_result canonical_key(const Canonical_catalog &catalog, const Canonical_item &item,
                               Parser_cache &cache, const Canonical_options &options) {
  Canonical_result out;
  out.id = item.id;
  Context context(catalog, options, cache);
  try {
    if (item.kind == Canonical_kind::query) {
      Parsed p = parse_query(item.text, context);
      Canon c(context, p.sql, p.tree, 0);
      Query_out q = c.view(p.at, item.columns);
      std::string key = key_prefix('q');
      print(q.key, &key);
      out.key = std::move(key);
    } else if (item.kind == Canonical_kind::partitioning) {
      Parsed p = parse_partitioning(item.text, context);
      const Canonical_table *table = item.table.empty() ? nullptr : find_table(catalog, item.table);
      Canon c(context, p.sql, p.tree, 0);
      Ir x = c.partitioning(p.at, table, table == nullptr ? item.table : std::string());
      std::string key = key_prefix('p');
      print(x, &key);
      out.key = std::move(key);
    } else {
      Parsed p = parse(k_expr_prefix, item.text, context);
      const uint32_t root = p.tree.roots()[0];
      const uint32_t spec = p.tree.find(root, grammar::symbol("query_specification"));
      const uint32_t items = p.tree.find(root, grammar::symbol("select_item_list"));
      if (spec == npos || items == npos || p.tree.end(items) != p.tree.end(root) ||
          p.tree.end(spec) != p.tree.end(items)) {
        fail("syntax-error", "not an expression");
      }
      const Canonical_table *table = item.table.empty() ? nullptr : find_table(catalog, item.table);
      Canon c(context, p.sql, p.tree, 0);
      Ir x = c.expression(items, table, table == nullptr ? item.table : std::string());
      std::string key = key_prefix('e');
      if (!item.column.empty()) {
        if (auto d = default_literal_key(x, table, item.column)) {
          out.key = key + *d;
          return out;
        }
      }
      print(x, &key);
      out.key = std::move(key);
    }
  } catch (const Fail &f) {
    out.key.reset();
    out.reason = f.reason;
    out.detail = f.detail;
  }
  return out;
}

// ---------------------------------------------------------------- JSON

namespace {

std::string str(const rapidjson::Value &v) {
  return v.IsString() ? std::string(v.GetString(), v.GetStringLength()) : std::string();
}

struct Kind_name {
  const char *name;
  Canonical_kind kind;
};

// The request's `kind` spellings, in the order of Canonical_kind.
constexpr Kind_name k_kinds[] = {
    {"query", Canonical_kind::query},
    {"expression", Canonical_kind::expression},
    {"partitioning", Canonical_kind::partitioning},
};

}  // namespace

std::string supported_canonical_kinds() {
  std::string out;
  for (const auto &k : k_kinds) {
    if (!out.empty()) out += ' ';
    out += k.name;
  }
  return out;
}

bool parse_canonical_request(std::string_view json, Canonical_request *out, std::string *error) {
  rapidjson::Document doc;
  doc.Parse(json.data(), json.size());
  if (doc.HasParseError() || !doc.IsObject()) {
    *error = "not a JSON object";
    return false;
  }
  if (!doc.HasMember("format") || !doc["format"].IsInt() || doc["format"].GetInt() != k_canonical_format) {
    *error = "format must be 1";
    return false;
  }
  if (doc.HasMember("database")) out->catalog.database = str(doc["database"]);
  if (doc.HasMember("charset") && doc["charset"].IsString()) out->catalog.charset = str(doc["charset"]);
  auto columns_of = [](const rapidjson::Value &v) {
    std::vector<Canonical_column> cols;
    if (!v.HasMember("columns") || !v["columns"].IsArray()) return cols;
    for (const auto &c : v["columns"].GetArray()) {
      Canonical_column col;
      if (c.IsString()) {
        col.name = str(c);
      } else if (c.IsObject() && c.HasMember("name")) {
        col.name = str(c["name"]);
        if (c.HasMember("column_type")) col.column_type = str(c["column_type"]);
      } else {
        continue;
      }
      cols.push_back(std::move(col));
    }
    return cols;
  };
  if (doc.HasMember("tables") && doc["tables"].IsArray()) {
    for (const auto &t : doc["tables"].GetArray()) {
      if (!t.IsObject() || !t.HasMember("name")) continue;
      Canonical_table table;
      table.name = str(t["name"]);
      table.columns = columns_of(t);
      out->catalog.tables.push_back(std::move(table));
    }
  }
  if (doc.HasMember("views") && doc["views"].IsArray()) {
    for (const auto &v : doc["views"].GetArray()) {
      if (!v.IsObject() || !v.HasMember("name")) continue;
      Canonical_view view;
      view.name = str(v["name"]);
      for (auto &col : columns_of(v)) view.columns.push_back(std::move(col.name));
      if (v.HasMember("definition")) view.definition = str(v["definition"]);
      out->catalog.views.push_back(std::move(view));
    }
  }
  if (doc.HasMember("routines") && doc["routines"].IsArray()) {
    for (const auto &r : doc["routines"].GetArray()) {
      if (!r.IsObject() || !r.HasMember("name")) continue;
      if (r.HasMember("kind") && str(r["kind"]) != "function") continue;
      out->catalog.functions.push_back(str(r["name"]));
    }
  }
  if (!doc.HasMember("items") || !doc["items"].IsArray()) {
    *error = "items must be an array";
    return false;
  }
  for (const auto &v : doc["items"].GetArray()) {
    if (!v.IsObject() || !v.HasMember("id") || !v.HasMember("text") || !v["text"].IsString()) {
      *error = "an item needs id and text";
      return false;
    }
    Canonical_item it;
    if (v["id"].IsString()) {
      it.id = str(v["id"]);
    } else {  // a number or another value, echoed as its JSON text
      rapidjson::StringBuffer buf;
      rapidjson::Writer<rapidjson::StringBuffer> w(buf);
      v["id"].Accept(w);
      it.id = buf.GetString();
    }
    it.text = str(v["text"]);
    const std::string kind = v.HasMember("kind") ? str(v["kind"]) : "query";
    const auto known = std::find_if(std::begin(k_kinds), std::end(k_kinds),
                                    [&](const Kind_name &k) { return kind == k.name; });
    if (known == std::end(k_kinds)) {
      *error = "an item's kind is one of: " + supported_canonical_kinds();
      return false;
    }
    it.kind = known->kind;
    if (v.HasMember("columns") && v["columns"].IsArray()) {
      std::vector<std::string> cols;
      for (const auto &c : v["columns"].GetArray()) cols.push_back(str(c));
      it.columns = std::move(cols);
    }
    if (v.HasMember("table")) it.table = str(v["table"]);
    if (v.HasMember("column")) it.column = str(v["column"]);
    out->items.push_back(std::move(it));
  }
  return true;
}

std::string canonical_json(const std::vector<Canonical_result> &results) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  auto s = [&](const std::string &v) { w.String(v.c_str(), static_cast<rapidjson::SizeType>(v.size())); };
  w.StartObject();
  w.Key("format");
  w.Int(k_canonical_format);
  w.Key("items");
  w.StartArray();
  for (const auto &r : results) {
    w.StartObject();
    w.Key("id");
    s(r.id);
    w.Key("key");
    if (r.key) s(*r.key); else w.Null();
    w.Key("reason");
    if (r.key) w.Null(); else s(r.reason);
    if (!r.key && !r.detail.empty()) {
      w.Key("detail");
      s(r.detail);
    }
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return buf.GetString();
}

}  // namespace mdbls
