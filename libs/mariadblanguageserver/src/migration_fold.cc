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

#include "mdbls/migration_fold.h"

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include "mdbls/keywords.h"
#include "mdbls/sql_names.h"
#include "mdbls/syntax_tree.h"
#include "mdbparse.h"
#include "text_util.h"

namespace mdbls {
namespace {

// ---------------------------------------------------------------------------
// The request

Edit_error bad_request(std::string message) { return {std::nullopt, "bad-request", std::move(message)}; }

}  // namespace

std::variant<Fold_request, Edit_error> parse_fold_request(std::string_view json) {
  rapidjson::Document d;
  d.Parse(json.data(), json.size());
  if (d.HasParseError() || !d.IsObject()) return bad_request("the request is not a JSON object");
  for (auto it = d.MemberBegin(); it != d.MemberEnd(); ++it) {
    const std::string_view key(it->name.GetString(), it->name.GetStringLength());
    if (key != "format" && key != "schema" && key != "statements") {
      return bad_request("unknown member \"" + std::string(key) + "\"");
    }
  }
  if (!d.HasMember("format") || !d["format"].IsInt() || d["format"].GetInt() != 1) {
    return bad_request("\"format\" is not 1");
  }
  Fold_request out;
  if (d.HasMember("schema")) {
    if (!d["schema"].IsString() || d["schema"].GetStringLength() == 0) {
      return bad_request("\"schema\" is not a non-empty string");
    }
    out.schema.assign(d["schema"].GetString(), d["schema"].GetStringLength());
  }
  if (!d.HasMember("statements") || !d["statements"].IsArray()) {
    return bad_request("\"statements\" is not an array");
  }
  for (const auto &s : d["statements"].GetArray()) {
    const std::string at = "statement " + std::to_string(out.statements.size());
    if (!s.IsObject()) return bad_request(at + " is not an object");
    for (auto it = s.MemberBegin(); it != s.MemberEnd(); ++it) {
      const std::string_view key(it->name.GetString(), it->name.GetStringLength());
      if (key != "sql") return bad_request(at + ": unknown member \"" + std::string(key) + "\"");
    }
    if (!s.HasMember("sql") || !s["sql"].IsString()) return bad_request(at + ": \"sql\" is not a string");
    out.statements.emplace_back(s["sql"].GetString(), s["sql"].GetStringLength());
  }
  return out;
}

namespace {

// ---------------------------------------------------------------------------
// Statements read into clauses

// The grammar symbols the fold looks for; fold_missing_grammar_symbols()
// checks that the grammar has each.
#define FOLD_SYMBOLS(S) \
  S(verb_clause) S(alter) S(TABLE_SYM) S(alter_options) S(opt_if_exists) S(table_ident) \
  S(opt_lock_wait_timeout) S(alter_commands) S(alter_list) S(alter_list_item) S(add_column) S(column_def) \
  S(references) S(field_spec) S(opt_place) S(FIRST_SYM) S(AFTER_SYM) S(ident) S(field_ident) S(ADD) S(key_def) \
  S(constraint_def) S(CHANGE) S(MODIFY_SYM) S(DROP) S(FOREIGN) S(PRIMARY_SYM) S(key_or_index) S(CONSTRAINT) \
  S(RENAME) S(COLUMN_SYM) S(opt_if_exists_table_element) S(opt_if_not_exists_table_element) \
  S(opt_if_not_exists) S(opt_restrict) S(field_type_or_serial) S(qualified_field_type) S(field_def) \
  S(SERIAL_SYM) S(AS) S(attribute) S(NULL_SYM) S(DEFAULT) S(column_default_expr) S(AUTO_INC) S(asrow_attribute) \
  S(KEY_SYM) S(vcol_attribute) S(UNIQUE_SYM) S(opt_check_constraint) S(NEXTVAL_SYM) S(NEXT_SYM) S(PREVIOUS_SYM) \
  S(LASTVAL_SYM) S(SETVAL_SYM) S(constraint_key_type) S(opt_ident) S(opt_constraint) S(constraint) S(key_list) \
  S(key_part) S(key_part_simple) S(opt_ref_list) S(PERIOD_SYM) S(SYSTEM)

struct Symbols {
#define S(x) int x = grammar::symbol(#x);
  FOLD_SYMBOLS(S)
#undef S
};

constexpr const char *k_symbol_names[] = {
#define S(x) #x,
    FOLD_SYMBOLS(S)
#undef S
};

const Symbols &sym() {
  static const Symbols s;
  return s;
}

constexpr uint32_t k_npos = Syntax_tree::npos;

enum class Kind : uint8_t {
  add_column,
  modify_column,
  change_column,
  drop_column,
  rename_column,
  add_key,
  drop_key,
};

// What kind of key a clause adds or drops; `constraint` is DROP CONSTRAINT,
// which may be a check or a foreign key.
enum class Key_kind : uint8_t { index, primary, foreign, check, constraint };

// What a column's definition gives the rows a table has.
struct Fill {
  std::string type;                    // the type as written, lower case, no blanks
  std::optional<std::string> fallback;  // the DEFAULT as written
  bool not_null = false;
  bool explicit_null = false;
  bool special = false;  // generated, AUTO_INCREMENT, SERIAL or a sequence default
};

struct Clause {
  Kind kind = Kind::add_column;
  std::string text;  // as written, or as the fold wrote it
  // Columns: the column as it is before the clause, its name after it
  // (both the same but for CHANGE and RENAME COLUMN), and the old name as
  // written (CHANGE writes it again).
  std::string column;
  std::string new_name;
  std::string column_written;
  std::string spec;   // field_spec as written: the name and the definition
  std::string place;  // opt_place as written; "" for none
  std::string after;  // AFTER's column
  bool expression = false;
  // An expression's words, unquoted: every column it may name, and more.
  std::vector<std::string> expression_words;
  Fill fill;
  // Keys.
  Key_kind key_kind = Key_kind::index;
  std::string key;  // its name, PRIMARY for the primary key; "" when unnamed
  std::vector<std::string> key_columns;
  Alter_names names;
  Migration_clause tag;
};

struct Parsed {
  bool alter = false;  // an ALTER TABLE whose every clause the fold reads
  std::string table;
  std::vector<Clause> clauses;
};

bool literal(std::string_view v) {
  v = trim(v);
  if (v.empty()) return false;
  if (iequals(v, "NULL") || iequals(v, "TRUE") || iequals(v, "FALSE")) return true;
  if (v.front() == '\'') {
    for (size_t k = 1; k < v.size(); ++k) {
      if (v[k] == '\\') {
        ++k;
      } else if (v[k] == '\'') {
        if (k + 1 < v.size() && v[k + 1] == '\'') ++k;
        else return k + 1 == v.size();
      }
    }
    return false;
  }
  size_t k = v.front() == '-' || v.front() == '+' ? 1 : 0;
  if (k == v.size() || !(std::isdigit(static_cast<unsigned char>(v[k])) || v[k] == '.')) return false;
  for (; k < v.size(); ++k) {
    const char c = v[k];
    if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.' && c != 'e' && c != 'E' && c != '-' && c != '+') {
      return false;
    }
  }
  return true;
}

std::string squeezed_lower(std::string_view s) {
  std::string out;
  for (const char c : s) {
    if (!std::isspace(static_cast<unsigned char>(c))) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

class Reader {
 public:
  Reader(std::string_view sql, const Syntax_tree &t) : m_sql(sql), m_t(t) {}

  std::optional<Parsed> read(const std::string &schema) {
    const auto &s = sym();
    if (m_t.empty() || m_t.roots().size() != 1) return std::nullopt;
    const uint32_t root = m_t.roots()[0];
    // One statement: nothing after it but blanks.
    if (!trim(m_sql.substr(m_t.end(root))).empty()) return std::nullopt;
    const uint32_t verb = m_t.find(root, s.verb_clause);
    if (verb == k_npos || m_t.children(verb).empty()) return std::nullopt;
    const uint32_t n = m_t.children(verb)[0];
    if (m_t.node(n).symbol != s.alter || child(n, s.TABLE_SYM) == k_npos) return std::nullopt;
    // ALTER ONLINE / IGNORE, IF EXISTS, WAIT n: not read.
    if (tokens(child(n, s.alter_options)) || tokens(child(n, s.opt_if_exists)) ||
        tokens(child(n, s.opt_lock_wait_timeout))) {
      return std::nullopt;
    }
    Parsed out;
    const uint32_t ti = child(n, s.table_ident);
    std::vector<uint32_t> ids;
    for (const uint32_t c : m_t.children(ti)) {
      if (m_t.node(c).symbol == s.ident) ids.push_back(c);
    }
    if (ids.empty() || ids.size() > 2) return std::nullopt;
    // A qualifier names the request's schema, or the statement is not read.
    if (ids.size() == 2 && (schema.empty() || name(ids[0]) != schema)) return std::nullopt;
    out.table = name(ids.back());
    // A list of clauses alone: no partitioning, no table-wide command.
    const uint32_t cmds = child(n, s.alter_commands);
    if (cmds == k_npos || m_t.children(cmds).empty()) return std::nullopt;
    const uint32_t list = m_t.children(cmds)[0];
    if (m_t.node(list).symbol != s.alter_list) return std::nullopt;
    for (const uint32_t c : m_t.children(cmds)) {
      if (c != list && tokens(c)) return std::nullopt;
    }
    for (const uint32_t item : m_t.find_all(list, s.alter_list_item)) {
      auto c = clause(item);
      if (!c) return std::nullopt;
      c->text = std::string(text(item));
      if (c->kind == Kind::add_key && c->key_kind == Key_kind::foreign) {
        // As edit names them (foreign_key_names): the table it references,
        // or, its own, the referenced columns.
        const std::string ref = c->names.tables[0];
        if (ref == out.table) c->names.tables.clear();
        if (!iequals(ref, out.table)) c->names.exclusive.clear();
      }
      out.clauses.push_back(std::move(*c));
    }
    if (out.clauses.empty()) return std::nullopt;
    out.alter = true;
    return out;
  }

 private:
  std::string_view text(uint32_t n) const { return m_t.text(m_sql, n); }
  std::string name(uint32_t n) const { return n == k_npos ? "" : unquote_name(text(n)); }
  uint32_t child(uint32_t n, int symbol) const { return n == k_npos ? k_npos : m_t.child(n, symbol); }
  bool has(uint32_t n, int symbol) const { return child(n, symbol) != k_npos; }
  bool tokens(uint32_t n) const { return n != k_npos && m_t.node(n).token_count > 0; }
  // The words of node `n`: a column an expression names is one of them.
  void words(uint32_t n, std::vector<std::string> &out) const {
    if (n == k_npos) return;
    const auto &nd = m_t.node(n);
    for (uint32_t k = nd.first_token; k < nd.first_token + nd.token_count; ++k) {
      const auto &tk = m_t.tokens()[k];
      out.push_back(unquote_name(m_sql.substr(tk.begin, tk.end - tk.begin)));
    }
  }
  // A name of one part.
  std::optional<std::string> simple(uint32_t field_ident) const {
    if (field_ident == k_npos || m_t.children(field_ident).size() != 1) return std::nullopt;
    return name(field_ident);
  }

  std::optional<Clause> clause(uint32_t item) {
    const auto &s = sym();
    const auto ch = m_t.children(item);
    if (ch.empty()) return std::nullopt;
    const int first = m_t.node(ch[0]).symbol;
    if (tokens(child(item, s.opt_if_exists_table_element))) return std::nullopt;
    if (first == s.add_column) {
      if (tokens(child(ch[0], s.opt_if_not_exists_table_element))) return std::nullopt;
      const uint32_t cd = child(item, s.column_def);
      if (cd == k_npos || has(cd, s.references)) return std::nullopt;
      Clause c;
      c.kind = Kind::add_column;
      if (!column_spec(child(cd, s.field_spec), c) || !place(child(item, s.opt_place), c)) return std::nullopt;
      c.names.defines = {c.column};
      return c;
    }
    if (first == s.MODIFY_SYM || first == s.CHANGE) {
      Clause c;
      if (!column_spec(child(item, s.field_spec), c) || !place(child(item, s.opt_place), c)) return std::nullopt;
      if (first == s.CHANGE) {
        const uint32_t old = child(item, s.field_ident);
        const auto o = simple(old);
        if (!o) return std::nullopt;
        c.kind = Kind::change_column;
        c.new_name = c.column;
        c.column = *o;
        c.column_written = std::string(text(old));
        c.names.renames = {c.column};
        c.names.defines = {c.new_name};
      } else {
        c.kind = Kind::modify_column;
        c.names.modifies = {c.column};
      }
      return c;
    }
    if (first == s.DROP) {
      Clause c;
      c.kind = Kind::drop_key;
      if (has(item, s.PERIOD_SYM) || has(item, s.SYSTEM)) return std::nullopt;
      if (has(item, s.FOREIGN)) {
        c.key_kind = Key_kind::foreign;
      } else if (has(item, s.PRIMARY_SYM)) {
        c.key_kind = Key_kind::primary;
        c.key = "PRIMARY";
      } else if (has(item, s.key_or_index)) {
        c.key_kind = Key_kind::index;
      } else if (has(item, s.CONSTRAINT)) {
        c.key_kind = Key_kind::constraint;
      } else {
        if (tokens(child(item, s.opt_restrict))) return std::nullopt;
        const auto col = simple(child(item, s.field_ident));
        if (!col) return std::nullopt;
        c.kind = Kind::drop_column;
        c.column = c.new_name = *col;
        c.names.drops = {c.column};
        return c;
      }
      if (c.key_kind != Key_kind::primary) {
        const auto k = simple(child(item, s.field_ident));
        if (!k) return std::nullopt;
        c.key = *k;
      }
      // A foreign key may reference any table: which one is not written.
      c.names.keys = {{c.key, c.key_kind == Key_kind::foreign || c.key_kind == Key_kind::constraint, false}};
      return c;
    }
    if (first == s.RENAME && has(item, s.COLUMN_SYM)) {
      std::vector<uint32_t> ids;
      for (const uint32_t x : ch) {
        if (m_t.node(x).symbol == s.ident) ids.push_back(x);
      }
      if (ids.size() != 2) return std::nullopt;
      Clause c;
      c.kind = Kind::rename_column;
      c.column = name(ids[0]);
      c.new_name = name(ids[1]);
      c.names.renames = {c.column};
      c.names.defines = {c.new_name};
      return c;
    }
    if (first == s.ADD) {
      if (const uint32_t kd = child(item, s.key_def); kd != k_npos) return key(kd);
      if (const uint32_t cd = child(item, s.constraint_def); cd != k_npos) {
        Clause c;
        c.kind = Kind::add_key;
        c.key_kind = Key_kind::check;
        c.key = name(child(child(child(cd, s.opt_constraint), s.constraint), s.opt_ident));
        c.names.keys = {{c.key, true, true}};
        c.names.expression = c.expression = true;
        words(cd, c.expression_words);
        return c;
      }
    }
    return std::nullopt;
  }

  // The name and definition of field_spec `spec`.
  bool column_spec(uint32_t spec, Clause &c) {
    const auto &s = sym();
    if (spec == k_npos || tokens(child(spec, s.opt_check_constraint))) return false;
    const uint32_t id = child(spec, s.field_ident);
    const auto n = simple(id);
    if (!n) return false;
    c.column = c.new_name = *n;
    c.column_written = std::string(text(id));
    c.spec = std::string(text(spec));
    const uint32_t ftos = child(spec, s.field_type_or_serial);
    if (ftos == k_npos) return false;
    if (has(ftos, s.SERIAL_SYM)) {
      c.fill.special = true;
      // SERIAL is a key of its own.
      return false;
    }
    c.fill.type = squeezed_lower(text(child(ftos, s.qualified_field_type)));
    const uint32_t def = child(ftos, s.field_def);
    if (has(def, s.AS)) {
      c.fill.special = true;
      c.expression = true;
    }
    for (const uint32_t a : def == k_npos ? std::vector<uint32_t>{} : m_t.find_all(def, s.attribute)) {
      if (has(a, s.NULL_SYM)) c.fill.explicit_null = true;
      if (has(a, s.AUTO_INC) || has(a, s.SERIAL_SYM)) c.fill.special = true;
      if (const uint32_t e = child(a, s.column_default_expr); e != k_npos) {
        c.fill.fallback = std::string(trim(text(e)));
        for (const int seq : {s.NEXTVAL_SYM, s.NEXT_SYM, s.PREVIOUS_SYM, s.LASTVAL_SYM, s.SETVAL_SYM}) {
          if (m_t.find(e, seq) != k_npos) c.fill.special = true;
        }
        if (!literal(*c.fill.fallback)) c.expression = true;
      }
    }
    for (const uint32_t a : def == k_npos ? std::vector<uint32_t>{} : m_t.find_all(def, s.asrow_attribute)) {
      if (has(a, s.NULL_SYM)) c.fill.not_null = true;
      // A column's own PRIMARY KEY or KEY: a key the fold does not follow.
      if (has(a, s.KEY_SYM)) return false;
    }
    for (const uint32_t a : def == k_npos ? std::vector<uint32_t>{} : m_t.find_all(def, s.vcol_attribute)) {
      if (has(a, s.UNIQUE_SYM)) return false;
    }
    c.names.expression = c.expression;
    if (c.expression) words(def, c.expression_words);
    return true;
  }

  bool place(uint32_t p, Clause &c) {
    const auto &s = sym();
    if (!tokens(p)) return true;
    c.place = std::string(text(p));
    if (has(p, s.AFTER_SYM)) {
      c.after = name(child(p, s.ident));
      if (c.after.empty()) return false;
      c.names.refers.push_back(c.after);
    }
    return true;
  }

  std::optional<Clause> key(uint32_t kd) {
    const auto &s = sym();
    if (tokens(child(kd, s.opt_if_not_exists))) return std::nullopt;
    Clause c;
    c.kind = Kind::add_key;
    const std::string constraint = name(child(child(child(kd, s.opt_constraint), s.constraint), s.opt_ident));
    std::string own = name(child(kd, s.opt_ident));
    if (own.empty()) own = name(child(kd, s.ident));
    if (const uint32_t kl = child(kd, s.key_list); kl != k_npos) {
      for (const uint32_t kp : m_t.find_all(kl, s.key_part)) c.key_columns.push_back(name(m_t.find(kp, s.ident)));
    } else if (const uint32_t kps = child(kd, s.key_part_simple); kps != k_npos) {
      c.key_columns.push_back(name(m_t.find(kps, s.ident)));
    }
    if (c.key_columns.empty()) return std::nullopt;
    c.names.refers = c.key_columns;
    if (has(kd, s.FOREIGN)) {
      c.key_kind = Key_kind::foreign;
      c.key = constraint.empty() ? own : constraint;
      c.names.keys = {{c.key, true, true}};
      // Its index, named by the server when unnamed.
      c.names.keys.push_back({own.empty() ? c.key_columns[0] : own, false, true});
      const uint32_t refs = child(kd, s.references);
      const uint32_t rt = child(refs, s.table_ident);
      if (rt == k_npos) return std::nullopt;
      std::string ref_table;
      for (const uint32_t x : m_t.children(rt)) {
        if (m_t.node(x).symbol == s.ident) ref_table = name(x);
      }
      std::vector<std::string> ref_columns;
      for (const uint32_t x : m_t.find_all(child(refs, s.opt_ref_list), s.ident)) ref_columns.push_back(name(x));
      if (ref_table.empty()) return std::nullopt;
      c.names.tables = {ref_table};
      c.names.exclusive = ref_columns;
      return c;
    }
    if (const uint32_t ckt = child(kd, s.constraint_key_type); ckt != k_npos && has(ckt, s.PRIMARY_SYM)) {
      c.key_kind = Key_kind::primary;
      c.key = "PRIMARY";
    } else {
      c.key_kind = Key_kind::index;
      // Unnamed, the server names it after its first column.
      c.key = !own.empty() ? own : !constraint.empty() ? constraint : c.key_columns[0];
    }
    c.names.keys = {{c.key, false, true}};
    return c;
  }

  std::string_view m_sql;
  const Syntax_tree &m_t;
};

// ---------------------------------------------------------------------------
// Tags, as edit writes them

void tag(Clause &c, const std::string &table) {
  Migration_clause &m = c.tag;
  m.table = table;
  m.new_name.clear();
  switch (c.kind) {
    case Kind::add_column:
      m.action = Migration_action::add;
      m.object = Migration_object::column;
      m.name = c.new_name;
      break;
    case Kind::modify_column:
      m.action = Migration_action::alter;
      m.object = Migration_object::column;
      m.name = c.column;
      break;
    case Kind::change_column:
      m.action = Migration_action::alter;
      m.object = Migration_object::column;
      m.name = c.column;
      if (c.new_name != c.column) m.new_name = c.new_name;
      break;
    case Kind::rename_column:
      m.action = Migration_action::rename;
      m.object = Migration_object::column;
      m.name = c.column;
      m.new_name = c.new_name;
      break;
    case Kind::drop_column:
      m.action = Migration_action::drop;
      m.object = Migration_object::column;
      m.name = c.column;
      break;
    case Kind::add_key:
    case Kind::drop_key:
      m.action = c.kind == Kind::add_key ? Migration_action::add : Migration_action::drop;
      m.object = c.key_kind == Key_kind::primary   ? Migration_object::primary_key
                 : c.key_kind == Key_kind::foreign ? Migration_object::foreign_key
                 : c.key_kind == Key_kind::index   ? Migration_object::index
                                                   : Migration_object::check;
      m.name = c.key;
      break;
  }
  m.spec = c.text;
}

// ---------------------------------------------------------------------------
// Folding

bool has_name(const std::vector<std::string> &v, const std::string &col) {
  return std::any_of(v.begin(), v.end(), [&](const std::string &c) { return iequals(c, col); });
}

// Whether clause `x` names column `col` as written, not counting its
// expression.
bool names_column_as_written(const Clause &x, const std::string &col) {
  const Alter_names &n = x.names;
  for (const auto *v : {&n.defines, &n.modifies, &n.renames, &n.drops, &n.refers, &n.exclusive}) {
    if (has_name(*v, col)) return true;
  }
  return false;
}

// Whether clause `x` names column `col` in any way: as written, or as a
// word of its expression.
bool names_column(const Clause &x, const std::string &col) {
  if (col.empty()) return false;
  if (names_column_as_written(x, col)) return true;
  return x.expression && (x.expression_words.empty() || has_name(x.expression_words, col));
}

bool names_key(const Clause &x, const std::string &key) {
  return std::any_of(x.names.keys.begin(), x.names.keys.end(), [&](const Alter_key &k) { return iequals(k.name, key); });
}

// Rows the table has get the same value from the ADD of `e` and from the
// definition `l` gives it after (rule a): NULL, or one default of one type.
bool same_fill(const Fill &e, const Fill &l) {
  if (e.special || l.special) return false;
  // A TIMESTAMP is NOT NULL unless it says NULL, under
  // explicit_defaults_for_timestamp=OFF.
  auto not_null = [](const Fill &f) { return f.not_null || (f.type.starts_with("timestamp") && !f.explicit_null); };
  auto null = [&](const Fill &f) { return !not_null(f) && (!f.fallback || iequals(*f.fallback, "NULL")); };
  if (null(e) && null(l)) return true;
  return e.fallback == l.fallback && not_null(e) == not_null(l) && e.type == l.type;
}

// DROP FOREIGN KEY and DROP CONSTRAINT do not say which table the key
// references: any.
bool reaches_any(const Clause &x) {
  return x.kind == Kind::drop_key && (x.key_kind == Key_kind::foreign || x.key_kind == Key_kind::constraint);
}

struct Entry {
  bool alter = false;  // an ALTER TABLE the fold reads; else a barrier
  std::string table;
  std::vector<Clause> clauses;
  std::set<size_t> from;
  bool changed = false;
};

// Where an earlier clause is: entry and clause index.
struct At {
  size_t entry;
  size_t clause;
};

class Folder {
 public:
  Folder(const std::vector<Parsed> &parsed, const std::set<size_t> &fixed) : m_parsed(parsed), m_fixed(fixed) {}

  std::vector<Entry> run() {
    for (size_t k = 0; k < m_parsed.size(); ++k) {
      const Parsed &p = m_parsed[k];
      Entry cur;
      cur.alter = p.alter;
      cur.table = p.table;
      cur.from = {k};
      m_out.push_back(std::move(cur));
      if (!p.alter) continue;
      for (const Clause &l : p.clauses) {
        if (m_fixed.contains(k) || !fold(l, k)) m_out.back().clauses.push_back(l);
      }
      // Every clause went into an earlier statement.
      if (m_out.back().clauses.empty()) m_out.pop_back();
    }
    return std::move(m_out);
  }

 private:
  // Folds clause `l` of input `k` into an earlier clause of its table, if
  // the rules allow.  Earlier entries are m_out but the last one, which is
  // `l`'s own statement.
  bool fold(const Clause &l, size_t k) {
    const bool column_op = l.kind == Kind::modify_column || l.kind == Kind::change_column || l.kind == Kind::drop_column;
    if (!column_op && l.kind != Kind::drop_key) return false;
    if (l.kind == Kind::drop_key && (l.key_kind == Key_kind::foreign || l.key_kind == Key_kind::primary)) return false;
    const std::string &table = m_out.back().table;
    std::vector<At> between;
    // The clauses of `l`'s own statement before it.
    for (size_t c = 0; c < m_out.back().clauses.size(); ++c) between.push_back({m_out.size() - 1, c});
    std::optional<At> target;
    for (size_t e = m_out.size() - 1; e-- > 0 && !target;) {
      const Entry &en = m_out[e];
      if (!en.alter) return false;
      if (en.table != table) {
        std::vector<Alter_names> theirs;
        for (const auto &x : en.clauses) theirs.push_back(x.names);
        if (alter_touches(en.table, theirs, table) || alter_touches(table, {l.names}, en.table)) return false;
        // A foreign key dropped, of theirs or of this table, may reference
        // the other table.
        if (l.kind == Kind::drop_key || std::any_of(en.clauses.begin(), en.clauses.end(), reaches_any)) return false;
        continue;
      }
      for (size_t c = en.clauses.size(); c-- > 0;) {
        const Clause &x = en.clauses[c];
        if (column_op ? defines(x, l.column) : names_key(x, l.key)) {
          target = At{e, c};
          break;
        }
        between.push_back({e, c});
      }
    }
    if (!target) return false;
    Entry &te = m_out[target->entry];
    const Clause &e = te.clauses[target->clause];
    auto clear_of = [&](auto pred) {
      return std::none_of(between.begin(), between.end(),
                          [&](const At &a) { return pred(m_out[a.entry].clauses[a.clause]); });
    };
    std::optional<Clause> folded;  // nullopt: both go
    if (l.kind == Kind::drop_key) {
      // Rule c: an index or a check added, then dropped.
      if (e.kind != Kind::add_key) return false;
      const bool index = e.key_kind == Key_kind::index && l.key_kind == Key_kind::index;
      const bool check = e.key_kind == Key_kind::check && (l.key_kind == Key_kind::constraint);
      if ((!index && !check) || e.key.empty()) return false;
      // An expression does not need an index: what names the key or its
      // columns as written does (a foreign key may use it).
      if (!clear_of([&](const Clause &x) {
            if (names_key(x, e.key)) return true;
            return std::any_of(e.key_columns.begin(), e.key_columns.end(),
                               [&](const std::string &col) { return names_column_as_written(x, col); });
          })) {
        return false;
      }
    } else {
      // The names that must stay as they are between the two.  The target
      // keeps its place, so its own AFTER does not matter; what `l`'s
      // expression names moves up with it.
      std::vector<std::string> kept = {e.column, e.new_name, l.new_name, l.after};
      kept.insert(kept.end(), l.expression_words.begin(), l.expression_words.end());
      if (!clear_of([&](const Clause &x) {
            return std::any_of(kept.begin(), kept.end(), [&](const std::string &n) { return names_column(x, n); });
          })) {
        return false;
      }
      // A place moves up only where no other column is placed between
      // (rule a); an expression moves up only past nothing.
      if (!l.place.empty() && !clear_of([](const Clause &x) { return !x.place.empty(); })) return false;
      if (l.expression && l.expression_words.empty() && !between.empty()) return false;
      if (l.kind == Kind::drop_column) {
        // Rule c: a column added, then dropped.
        if (e.kind != Kind::add_column) return false;
      } else if (e.kind == Kind::add_column) {
        // Rule a.
        if (!same_fill(e.fill, l.fill)) return false;
        folded = joined(e, l, Kind::add_column);
      } else if (e.kind == Kind::modify_column || e.kind == Kind::change_column) {
        // Rule b.
        folded = joined(e, l, e.column == l.new_name ? Kind::modify_column : Kind::change_column);
      } else {
        return false;
      }
    }
    // What stays at the target's place must go with the clauses before it
    // in its statement.
    if (folded) {
      for (size_t c = 0; c < target->clause; ++c) {
        if (alter_clauses_conflict(te.clauses[c].names, folded->names)) return false;
      }
    }
    if (folded) {
      tag(*folded, te.table);
      te.clauses[target->clause] = std::move(*folded);
    } else {
      te.clauses.erase(te.clauses.begin() + static_cast<ptrdiff_t>(target->clause));
    }
    te.from.insert(k);
    te.changed = true;
    return true;
  }

  // The clause defines column `col` as the later clause finds it.
  static bool defines(const Clause &x, const std::string &col) {
    switch (x.kind) {
      case Kind::add_column:
      case Kind::modify_column:
      case Kind::change_column:
      case Kind::rename_column:
        return iequals(x.new_name, col);
      default:
        return false;
    }
  }

  // `e` with `l`'s definition, name and place (its own place when `l` has
  // none).
  static Clause joined(const Clause &e, const Clause &l, Kind kind) {
    Clause c = l;
    c.kind = kind;
    c.column = kind == Kind::add_column ? l.new_name : e.column;
    c.column_written = e.column_written;
    if (l.place.empty()) {
      c.place = e.place;
      c.after = e.after;
    }
    c.names = Alter_names{};
    c.names.expression = l.expression;
    if (!c.after.empty()) c.names.refers = {c.after};
    std::string head;
    switch (kind) {
      case Kind::add_column:
        head = "ADD COLUMN ";
        c.names.defines = {c.new_name};
        break;
      case Kind::modify_column:
        head = "MODIFY COLUMN ";
        c.names.modifies = {c.new_name};
        break;
      default:
        head = "CHANGE COLUMN " + c.column_written + " ";
        c.names.renames = {c.column};
        c.names.defines = {c.new_name};
        break;
    }
    c.text = head + l.spec + (c.place.empty() ? "" : " " + c.place);
    return c;
  }

  const std::vector<Parsed> &m_parsed;
  const std::set<size_t> &m_fixed;
  std::vector<Entry> m_out;
};

std::string alter_sql(const std::string &table, const std::string &spec) {
  return "ALTER TABLE " + backtick_quote(table) + " " + spec;
}

// The statements of `entries`, merged by merge_alter_statements; nullopt,
// with the input to keep as written added to `fixed`, when the result
// breaks the answer's rules (an input in two statements, a statement not at
// its first input's place).
std::optional<Fold_result> assemble(std::vector<Entry> entries, const Fold_request &request,
                                    std::set<size_t> &fixed) {
  Fold_result out;
  // A statement emptied by an ADD and a DROP: its inputs go with what is
  // left of them elsewhere, or nowhere.
  std::vector<Entry> kept;
  std::vector<std::set<size_t>> emptied;
  for (auto &e : entries) {
    if (e.alter && e.clauses.empty()) emptied.push_back(e.from);
    else kept.push_back(std::move(e));
  }
  std::set<size_t> removed;
  for (const auto &gone : emptied) {
    auto home = std::find_if(kept.begin(), kept.end(), [&](const Entry &e) {
      return std::any_of(gone.begin(), gone.end(), [&](size_t i) { return e.from.contains(i); });
    });
    if (home != kept.end()) home->from.insert(gone.begin(), gone.end());
    else removed.insert(gone.begin(), gone.end());
  }
  // The statements to merge, `edit` naming the entry.
  std::vector<Migration_statement> ms;
  std::map<std::string, bool> tables;
  for (const auto &e : kept) {
    if (e.alter) tables[e.table] = true;
  }
  for (size_t i = 0; i < kept.size(); ++i) {
    const Entry &e = kept[i];
    Migration_statement m;
    m.edit = i;
    if (!e.alter) {
      m.sql = request.statements[*e.from.begin()];
      ms.push_back(std::move(m));
      continue;
    }
    m.table = e.table;
    for (size_t c = 0; c < e.clauses.size(); ++c) {
      Clause x = e.clauses[c];
      // A foreign key's table, or one DROP FOREIGN KEY / CONSTRAINT may
      // reach: any other.
      if (reaches_any(x)) {
        for (const auto &[t, unused] : tables) {
          if (t != e.table) x.names.tables.push_back(t);
        }
      }
      if (c > 0) m.spec += ", ";
      m.spec += x.text;
      m.names.push_back(x.names);
      Migration_clause mc = x.tag;
      mc.edit = i;
      m.clauses.push_back(std::move(mc));
    }
    if (e.clauses.size() == 1) static_cast<Migration_clause &>(m) = m.clauses[0];
    m.edit = i;
    m.spec = e.clauses.size() == 1 ? e.clauses[0].text : m.spec;
    m.sql = alter_sql(e.table, m.spec);
    ms.push_back(std::move(m));
  }
  merge_alter_statements(ms);

  std::map<size_t, size_t> seen;  // input -> output
  for (auto &m : ms) {
    Folded_statement f;
    std::set<size_t> from;
    if (m.clauses.empty()) {
      from = kept[m.edit].from;
    } else {
      for (const auto &c : m.clauses) from.insert(kept[c.edit].from.begin(), kept[c.edit].from.end());
    }
    f.from.assign(from.begin(), from.end());
    for (const size_t i : f.from) {
      if (seen.contains(i) || removed.contains(i)) {
        fixed.insert(i);
        return std::nullopt;
      }
      seen[i] = out.statements.size();
    }
    if (f.from.size() == 1) {
      f.sql = request.statements[f.from[0]];
    } else {
      f.sql = m.sql;
    }
    if (m.is_alter_table()) {
      f.tagged = true;
      f.tag = m;
      f.tag.spec.clear();
    }
    // Each at its first input's place.
    if (!out.statements.empty() && out.statements.back().from[0] > f.from[0]) {
      fixed.insert(f.from.back());
      return std::nullopt;
    }
    out.statements.push_back(std::move(f));
  }
  out.removed.assign(removed.begin(), removed.end());
  return out;
}

}  // namespace

namespace {

// One pass over the statements: each fold and merge the rules allow, as far
// as the statements as written let them be seen.
Fold_result fold_once(const Fold_request &request, Parser_cache &cache, const Fold_options &options) {
  std::vector<Parsed> parsed;
  mdbp_parser *p = cache.get(options.sql_mode, options.version_id, true);
  for (const auto &sql : request.statements) {
    std::optional<Parsed> one;
    mdbp_result r;
    if (p != nullptr && mdbp_parse_sql(p, sql.data(), sql.size(), &r) == MDBP_OK && r.accepted) {
      const Syntax_tree t = Syntax_tree::build(p, r, 0);
      one = Reader(sql, t).read(request.schema);
    }
    if (one) {
      for (auto &c : one->clauses) tag(c, one->table);
    }
    parsed.push_back(one.value_or(Parsed{}));
  }
  // Inputs kept as written grow until the answer keeps the rules; with
  // every input kept, it does.
  std::set<size_t> fixed;
  for (size_t round = 0; round <= request.statements.size() + 1; ++round) {
    if (auto r = assemble(Folder(parsed, fixed).run(), request, fixed)) return *r;
  }
  Fold_result same;
  for (size_t i = 0; i < request.statements.size(); ++i) same.statements.push_back({request.statements[i], {i}, false, {}});
  return same;
}

}  // namespace

std::vector<std::string> fold_missing_grammar_symbols() {
  std::vector<std::string> out;
  for (const char *n : k_symbol_names) {
    if (grammar::symbol(n) < 0) out.emplace_back(n);
  }
  return out;
}

Fold_result fold_migration(const Fold_request &request, Parser_cache &cache, const Fold_options &options) {
  // Passes until one changes nothing, so that folding the answer again
  // changes nothing either: a fold changes what merges, and an input kept
  // as written in one pass (its clauses would have ended in two
  // statements) may fold in the next.  Each pass that changes something
  // has fewer clauses or fewer statements.
  Fold_result done = fold_once(request, cache, options);
  for (;;) {
    Fold_request next{request.schema, {}};
    for (const auto &s : done.statements) next.statements.push_back(s.sql);
    Fold_result r = fold_once(next, cache, options);
    if (r.removed.empty() && r.statements.size() == next.statements.size()) return done;
    // In terms of the request's inputs.
    Fold_result composed;
    std::set<size_t> removed(done.removed.begin(), done.removed.end());
    for (const size_t j : r.removed) removed.insert(done.statements[j].from.begin(), done.statements[j].from.end());
    for (auto &s : r.statements) {
      if (s.from.size() == 1) {
        composed.statements.push_back(done.statements[s.from[0]]);
        continue;
      }
      std::set<size_t> from;
      for (const size_t j : s.from) from.insert(done.statements[j].from.begin(), done.statements[j].from.end());
      s.from.assign(from.begin(), from.end());
      composed.statements.push_back(std::move(s));
    }
    composed.removed.assign(removed.begin(), removed.end());
    done = std::move(composed);
  }
}

std::string fold_result_json(const Fold_result &result) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  auto str = [&](const char *key, const std::string &v) {
    w.Key(key);
    w.String(v.data(), static_cast<rapidjson::SizeType>(v.size()));
  };
  w.StartObject();
  w.Key("format");
  w.Int(1);
  w.Key("statements");
  w.StartArray();
  for (const auto &s : result.statements) {
    w.StartObject();
    str("sql", s.sql);
    w.Key("from");
    w.StartArray();
    for (const size_t i : s.from) w.Uint64(i);
    w.EndArray();
    if (s.tagged) {
      str("action", to_string(s.tag.action));
      str("object", to_string(s.tag.object));
      str("name", s.tag.name);
      if (!s.tag.table.empty()) str("table", s.tag.table);
      if (!s.tag.new_name.empty()) str("new_name", s.tag.new_name);
    }
    w.EndObject();
  }
  w.EndArray();
  w.Key("removed");
  w.StartArray();
  for (const size_t i : result.removed) w.Uint64(i);
  w.EndArray();
  w.EndObject();
  return buf.GetString();
}

std::string fold_error_json(const Edit_error &e) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  w.Key("error");
  w.StartObject();
  w.Key("kind");
  w.String(e.kind.c_str());
  w.Key("message");
  w.String(e.message.data(), static_cast<rapidjson::SizeType>(e.message.size()));
  w.EndObject();
  w.EndObject();
  return buf.GetString();
}

}  // namespace mdbls
