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

// Canonical keys (docs/canonical-format.md): the rewrite fixtures of
// tests/fixtures/rewrites, then one case per rule and per reason.

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "mdbls/canonical.h"
#include "mdbls/outline.h"
#include "test_util.h"

namespace mdbls {
namespace {

Outline outline_of(const std::string &text) {
  static Parser_pool pool(2);
  const auto index = Statement_index::build(text);
  return build_outline(text, index, pool);
}

Canonical_table table_of(const Table &t) {
  Canonical_table out;
  out.name = t.name;
  for (const auto &c : t.columns) out.columns.push_back({c.name, c.column_type.value_or("")});
  return out;
}

Canonical_result key_of(const Canonical_catalog &catalog, const Canonical_item &item) {
  static Parser_cache cache;
  return canonical_key(catalog, item, cache);
}

// The catalog of the fixture's setup: tables t, u, w and function twice.
Canonical_catalog setup_catalog(const std::string &database, const std::string &setup) {
  Canonical_catalog c;
  c.database = database;
  const auto o = outline_of(setup);
  for (const auto &s : o.catalog.schemas()) {
    for (const auto &t : s.tables) c.tables.push_back(table_of(t));
    for (const auto &r : s.routines) {
      if (r.kind == "function") c.functions.push_back(r.name);
    }
  }
  return c;
}

// A view case's query and column list.
Canonical_item view_item(const std::string &sql, bool stored) {
  Canonical_item it;
  it.kind = Canonical_kind::query;
  std::smatch m;
  if (stored) {
    static const std::regex re(R"(^CREATE .*?VIEW `[^`]+` AS ([\s\S]*)$)");
    EXPECT_TRUE(std::regex_match(sql, m, re)) << sql;
    it.text = m[1];
    return it;
  }
  static const std::regex re(R"(^CREATE VIEW \w+\s*(\(([^)]*)\))?\s*AS ([\s\S]*)$)");
  EXPECT_TRUE(std::regex_match(sql, m, re)) << sql;
  it.text = m[3];
  if (m[1].matched) {
    std::vector<std::string> cols;
    std::string all = m[2];
    size_t p = 0;
    while (p <= all.size()) {
      const size_t q = all.find(',', p);
      std::string c = all.substr(p, q == std::string::npos ? std::string::npos : q - p);
      while (!c.empty() && c.front() == ' ') c.erase(0, 1);
      while (!c.empty() && c.back() == ' ') c.pop_back();
      cols.push_back(c);
      if (q == std::string::npos) break;
      p = q + 1;
    }
    it.columns = cols;
  }
  return it;
}

// The expression inside PARTITION BY [LINEAR] HASH|RANGE|LIST|KEY [ALGORITHM = a] (...).
std::string partition_expression(const std::string &p) {
  static const std::regex re(R"(^PARTITION BY (?:LINEAR )?(?:HASH|RANGE|LIST|KEY(?: ALGORITHM\s*=\s*\w+)?)\s*\()",
                             std::regex::icase);
  std::smatch m;
  if (!std::regex_search(p, m, re)) return "";
  size_t i = static_cast<size_t>(m.length(0));
  int depth = 1;
  size_t j = i;
  for (; j < p.size() && depth > 0; ++j) {
    if (p[j] == '(') ++depth;
    if (p[j] == ')') --depth;
  }
  return p.substr(i, j - 1 - i);
}

// A table case's expressions, by a name that pairs them across the two
// texts: its checks (without the json_valid() the server adds to a JSON
// column), generated columns, defaults, ON UPDATE, the partitioning
// expression and the whole PARTITION BY clause.
std::map<std::string, Canonical_item> table_items(const std::string &sql, Canonical_table *table) {
  const auto o = outline_of(sql);
  std::map<std::string, Canonical_item> out;
  const Table *t = nullptr;
  for (const auto &s : o.catalog.schemas()) {
    if (!s.tables.empty()) t = &s.tables[0];
  }
  EXPECT_NE(t, nullptr) << sql;
  if (t == nullptr) return out;
  *table = table_of(*t);
  table->name = "x";
  auto add = [&](const std::string &id, const std::string &text, const std::string &column,
                 Canonical_kind kind = Canonical_kind::expression) {
    Canonical_item it;
    it.id = id;
    it.kind = kind;
    it.text = text;
    it.table = "x";
    it.column = column;
    out[id] = it;
  };
  static const std::regex json_valid(R"(^json_valid\(`(\w+)`\)$)");
  size_t n = 0;
  for (const auto &c : t->checks) {
    std::smatch m;
    if (std::regex_match(c.expression, m, json_valid)) {
      const Column *col = t->column(std::string(m[1]));
      if (col != nullptr && (col->type == "JSON" || col->type == "longtext")) continue;
    }
    add("check" + std::to_string(n++), c.expression, "");
  }
  for (const auto &c : t->columns) {
    if (c.generated) add("gen:" + c.name, *c.generated, "");
    if (c.default_value && *c.default_value != "NULL") add("def:" + c.name, *c.default_value, c.name);
    if (c.on_update) add("upd:" + c.name, *c.on_update, "");
  }
  const std::string pe = partition_expression(t->partitioning);
  if (!pe.empty()) add("part", pe, "");
  if (!t->partitioning.empty()) add("partitioning", t->partitioning, "", Canonical_kind::partitioning);
  return out;
}

struct Case_keys {
  std::map<std::string, Canonical_result> written, server;
};

class Rewrite_fixture : public ::testing::TestWithParam<std::string> {};

// For every case of a fixture, what was written and what the server stored
// give the same key, or both none; and every case named in `differs` gives
// another key.  Only the cases of k_no_key have none.
// SYSTEM_TIME INTERVAL ... STARTS: STARTS hangs on the session's time zone.
const std::set<std::string> k_no_key = {"part_system_time_interval", "part_system_time_auto"};

TEST_P(Rewrite_fixture, written_and_stored_agree) {
  const std::string json = test::read_fixture("../rewrites/" + GetParam());
  rapidjson::Document d;
  d.Parse(json.data(), json.size());
  ASSERT_FALSE(d.HasParseError());
  const Canonical_catalog base = setup_catalog(d["database"].GetString(), d["setup"].GetString());
  ASSERT_EQ(base.tables.size(), 3u);
  std::map<std::string, Case_keys> keys;
  size_t compared = 0, with_key = 0, no_key_cases = 0;
  for (const auto &c : d["cases"].GetArray()) {
    const std::string id = c["id"].GetString();
    if (c["server"].IsNull()) continue;
    Case_keys &k = keys[id];
    if (k_no_key.count(id) > 0) ++no_key_cases;
    for (const bool stored : {false, true}) {
      const std::string sql = c[stored ? "server" : "written"].GetString();
      auto &out = stored ? k.server : k.written;
      Canonical_catalog catalog = base;
      if (std::string(c["kind"].GetString()) == "view") {
        Canonical_item it = view_item(sql, stored);
        it.id = "v";
        out["v"] = key_of(catalog, it);
      } else {
        Canonical_table t;
        const auto items = table_items(sql, &t);
        catalog.tables.push_back(t);
        for (const auto &[iid, it] : items) out[iid] = key_of(catalog, it);
      }
    }
    ASSERT_EQ(k.written.size(), k.server.size()) << id;
    for (const auto &[iid, w] : k.written) {
      ASSERT_TRUE(k.server.count(iid)) << id << " " << iid;
      const auto &s = k.server.at(iid);
      ++compared;
      if (w.key) ++with_key;
      EXPECT_EQ(!w.key, k_no_key.count(id) > 0) << id << " " << iid << ": " << w.reason << " " << w.detail;
      EXPECT_EQ(w.key, s.key) << id << " " << iid << "\n  written: " << c["written"].GetString()
                              << "\n  reasons: " << w.reason << " " << w.detail << " / " << s.reason
                              << " " << s.detail;
    }
  }
  EXPECT_GT(compared, 140u);
  // Every other pair has a key today: a rule that stops giving one shows here.
  // (Each case of k_no_key a fixture has is one pair, its PARTITION BY clause.)
  EXPECT_EQ(with_key + no_key_cases, compared);
  for (const auto &c : d["cases"].GetArray()) {
    for (const auto &other : c["differs"].GetArray()) {
      const auto &a = keys[c["id"].GetString()].written;
      const auto &b = keys[other.GetString()].written;
      bool all_equal = !a.empty();
      for (const auto &[iid, r] : a) {
        if (!b.count(iid) || !r.key || b.at(iid).key != r.key) all_equal = false;
      }
      EXPECT_FALSE(all_equal) << c["id"].GetString() << " must differ from " << other.GetString();
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Canonical, Rewrite_fixture, ::testing::Values("mariadb-12.3.json"),
                         test::fixture_param_name);

// ---------------------------------------------------------------- rules

Canonical_catalog shop() {
  Canonical_catalog c;
  c.database = "shop";
  c.tables.push_back({"t", {{"id", "int(11)"}, {"a", "int(11)"}, {"b", "varchar(20)"},
                            {"d", "double"}, {"bits", "bit(3)"}, {"flag", "tinyint(1)"},
                            {"when_", "datetime"}}});
  c.tables.push_back({"u", {{"id", "int(11)"}, {"t_id", "int(11)"}, {"x", "varchar(20)"}}});
  c.views.push_back({"v", {}, "SELECT id AS vid, b FROM t"});
  c.functions.push_back("twice");
  return c;
}

std::optional<std::string> query_key(const std::string &text,
                                     std::optional<std::vector<std::string>> columns = {}) {
  Canonical_item it;
  it.kind = Canonical_kind::query;
  it.text = text;
  it.columns = std::move(columns);
  return key_of(shop(), it).key;
}

std::optional<std::string> expr_key(const std::string &text, const std::string &column = "") {
  Canonical_item it;
  it.kind = Canonical_kind::expression;
  it.text = text;
  it.table = "t";
  it.column = column;
  return key_of(shop(), it).key;
}

std::string query_reason(const std::string &text) {
  Canonical_item it;
  it.kind = Canonical_kind::query;
  it.text = text;
  const auto r = key_of(shop(), it);
  EXPECT_FALSE(r.key) << text;
  return r.reason;
}

std::string expr_reason(const std::string &text, const std::string &column = "") {
  Canonical_item it;
  it.kind = Canonical_kind::expression;
  it.text = text;
  it.table = "t";
  it.column = column;
  const auto r = key_of(shop(), it);
  EXPECT_FALSE(r.key) << text;
  return r.reason;
}

#define EXPECT_SAME_EXPR(a, b)                    \
  do {                                            \
    const auto ka = expr_key(a);                  \
    ASSERT_TRUE(ka) << (a);                       \
    EXPECT_EQ(ka, expr_key(b)) << (a) << " / " << (b); \
  } while (0)
#define EXPECT_OTHER_EXPR(a, b)                   \
  do {                                            \
    const auto ka = expr_key(a);                  \
    const auto kb = expr_key(b);                  \
    ASSERT_TRUE(ka) << (a);                       \
    ASSERT_TRUE(kb) << (b);                       \
    EXPECT_NE(ka, kb) << (a) << " / " << (b);     \
  } while (0)
#define EXPECT_SAME_QUERY(a, b)                   \
  do {                                            \
    const auto ka = query_key(a);                 \
    ASSERT_TRUE(ka) << (a);                       \
    EXPECT_EQ(ka, query_key(b)) << (a) << " / " << (b); \
  } while (0)
#define EXPECT_OTHER_QUERY(a, b)                  \
  do {                                            \
    const auto ka = query_key(a);                 \
    const auto kb = query_key(b);                 \
    ASSERT_TRUE(ka) << (a);                       \
    ASSERT_TRUE(kb) << (b);                       \
    EXPECT_NE(ka, kb) << (a) << " / " << (b);     \
  } while (0)

TEST(Canonical, case_quoting_and_parentheses) {
  EXPECT_SAME_EXPR("A > 0", "`a` > 0");
  EXPECT_SAME_EXPR("((a > 0))", "a > 0");
  EXPECT_SAME_EXPR("b = \"x\"", "b = 'x'");
  EXPECT_SAME_EXPR("b = 'it''s'", "b = 'it\\'s'");
  EXPECT_SAME_EXPR("b = 'a' 'b'", "b = 'ab'");
  EXPECT_SAME_EXPR("a = 007", "a = 7");
  EXPECT_OTHER_EXPR("b = 'x'", "b = 'X'");
  EXPECT_OTHER_EXPR("(a + 1) * 2", "a + 1 * 2");
  EXPECT_OTHER_EXPR("a - (1 - 2)", "a - 1 - 2");
  EXPECT_OTHER_EXPR("b = _latin1'x'", "b = 'x'");
}

TEST(Canonical, and_or_chains) {
  EXPECT_SAME_EXPR("a = 1 AND (a = 2 AND a = 3)", "(a = 1 AND a = 2) AND a = 3");
  EXPECT_SAME_EXPR("a = 1 OR (a = 2 OR a = 3)", "a = 1 || a = 2 || a = 3");
  EXPECT_SAME_EXPR("a = 1 && a = 2", "a = 1 AND a = 2");
  EXPECT_OTHER_EXPR("a = 1 AND (a = 2 OR a = 3)", "a = 1 AND a = 2 OR a = 3");
  // A bare column in AND / OR is <column> <> 0.
  EXPECT_SAME_EXPR("a OR b = 'x'", "a <> 0 OR b = 'x'");
}

TEST(Canonical, not_folds) {
  EXPECT_SAME_EXPR("NOT a = 3", "a <> 3");
  EXPECT_SAME_EXPR("!(a = 3)", "a != 3");
  EXPECT_SAME_EXPR("NOT a < 3", "a >= 3");
  EXPECT_SAME_EXPR("NOT a IS NULL", "a IS NOT NULL");
  EXPECT_SAME_EXPR("NOT a IN (1, 2)", "a NOT IN (1, 2)");
  EXPECT_SAME_EXPR("NOT a BETWEEN 1 AND 2", "a NOT BETWEEN 1 AND 2");
  EXPECT_SAME_EXPR("NOT b LIKE 'x%'", "b NOT LIKE 'x%'");
  EXPECT_SAME_EXPR("NOT (a = 1 AND b = 'x')", "a <> 1 OR b <> 'x'");
  EXPECT_SAME_EXPR("NOT a", "a = 0");
  EXPECT_SAME_EXPR("a IN (1)", "a = 1");
  EXPECT_OTHER_EXPR("NOT a <=> 1", "a <=> 1");
  EXPECT_OTHER_EXPR("NOT b REGEXP 'x'", "b REGEXP 'x'");
}

TEST(Canonical, isnull_is_an_operator) {
  EXPECT_SAME_EXPR("ISNULL(b)", "`b` is null");
  EXPECT_SAME_EXPR("NOT ISNULL(b)", "`b` is not null");
  EXPECT_SAME_EXPR("IF(ISNULL(b), 1, 2)", "if(`b` is null,1,2)");
  EXPECT_SAME_QUERY("SELECT id FROM t WHERE ISNULL(a)", "select `t`.`id` AS `id` from `t` where `t`.`a` is null");
  EXPECT_OTHER_EXPR("ISNULL(b)", "b IS NOT NULL");
  EXPECT_OTHER_EXPR("ISNULL(b)", "ISNULL(a)");
}

TEST(Canonical, operators_and_literals) {
  EXPECT_SAME_EXPR("a % 2", "a MOD 2");
  EXPECT_SAME_EXPR("MOD(a, 2)", "a MOD 2");
  EXPECT_SAME_EXPR("+a > 0", "a > 0");
  EXPECT_SAME_EXPR("a = TRUE", "a = 1");
  EXPECT_SAME_EXPR("a = b'1'", "a = 0x01");
  EXPECT_SAME_EXPR("a = X'0A'", "a = 0xa");
  EXPECT_SAME_EXPR("d = .5", "d = 0.5");
  EXPECT_OTHER_EXPR("d = 1.0", "d = 1");
  EXPECT_OTHER_EXPR("a = 1", "a = 0x01");
}

TEST(Canonical, functions) {
  EXPECT_SAME_EXPR("INSTR(b, 'x')", "locate('x', b)");
  EXPECT_SAME_EXPR("POSITION('x' IN b)", "LOCATE('x', b)");
  EXPECT_OTHER_EXPR("INSTR('x', b)", "INSTR(b, 'x')");
  EXPECT_SAME_EXPR("LENGTH(b)", "octet_length(b)");
  EXPECT_SAME_EXPR("CHARACTER_LENGTH(b)", "char_length(b)");
  EXPECT_OTHER_EXPR("LENGTH(b)", "CHAR_LENGTH(b)");
  EXPECT_SAME_EXPR("NOW()", "current_timestamp()");
  EXPECT_SAME_EXPR("CURRENT_TIMESTAMP", "current_timestamp()");
  EXPECT_SAME_EXPR("LOCALTIME", "curtime()");
  EXPECT_OTHER_EXPR("NOW(3)", "NOW()");
  EXPECT_SAME_EXPR("CURRENT_USER", "current_user()");
  EXPECT_SAME_EXPR("SUBSTRING(b FROM 2 FOR 3)", "substr(b, 2, 3)");
  EXPECT_SAME_EXPR("MID(b, 2, 3)", "substr(b, 2, 3)");
  EXPECT_SAME_EXPR("TRIM(LEADING FROM b)", "LTRIM(b)");
  EXPECT_SAME_EXPR("TRIM(BOTH FROM b)", "TRIM(b)");
  EXPECT_OTHER_EXPR("TRIM(LEADING 'x' FROM b)", "TRIM(TRAILING 'x' FROM b)");
  EXPECT_SAME_EXPR("DATE_ADD(when_, INTERVAL 1 DAY)", "when_ + INTERVAL 1 DAY");
  EXPECT_SAME_EXPR("ADDDATE(when_, 1)", "when_ + interval 1 day");
  EXPECT_SAME_EXPR("INTERVAL 1 DAY + when_", "when_ + INTERVAL 1 DAY");
  EXPECT_OTHER_EXPR("when_ + INTERVAL 1 DAY", "when_ - INTERVAL 1 DAY");
  EXPECT_SAME_EXPR("CONVERT(a, CHAR)", "cast(a as char charset utf8mb4)");
  EXPECT_SAME_EXPR("CAST(b AS UNSIGNED INTEGER)", "cast(b as unsigned)");
  EXPECT_SAME_EXPR("CAST(b AS SIGNED)", "CAST(b AS INT)");
  EXPECT_SAME_EXPR("b->'$.k'", "json_extract(b, '$.k')");
  EXPECT_SAME_EXPR("b->>'$.k'", "json_unquote(json_extract(b, '$.k'))");
  EXPECT_SAME_EXPR("NVL(a, 0)", "ifnull(a, 0)");
  EXPECT_SAME_EXPR("twice(a)", "shop.twice(a)");
  EXPECT_SAME_EXPR("NEXT VALUE FOR s", "nextval(`shop`.`s`)");
}

TEST(Canonical, cast_char_follows_the_connection_charset) {
  Canonical_catalog c = shop();
  c.charset = "latin1";
  Canonical_item a, b;
  a.kind = b.kind = Canonical_kind::expression;
  a.table = b.table = "t";
  a.text = "CAST(a AS CHAR)";
  b.text = "cast(a as char charset latin1)";
  EXPECT_EQ(key_of(c, a).key, key_of(c, b).key);
  b.text = "cast(a as char charset utf8mb4)";
  EXPECT_NE(key_of(c, a).key, key_of(c, b).key);
}

TEST(Canonical, literal_defaults_take_the_column_type) {
  EXPECT_EQ(expr_key("1.0", "d"), expr_key("1", "d"));
  EXPECT_EQ(expr_key("'5'", "a"), expr_key("5", "a"));
  EXPECT_EQ(expr_key("0", "bits"), expr_key("b'0'", "bits"));
  EXPECT_EQ(expr_key("b'101'", "bits"), expr_key("5", "bits"));
  EXPECT_EQ(expr_key("TRUE", "flag"), expr_key("1", "flag"));
  EXPECT_NE(expr_key("1.5", "d"), expr_key("1", "d"));
  EXPECT_EQ(expr_key("(1 + 1)", "a"), expr_key("1 + 1", "a"));
  // A rounded value, or a type whose stored form is not plain: no key.
  EXPECT_EQ(expr_reason("1.5", "a"), "unsupported");
  EXPECT_EQ(expr_reason("'2020-1-1'", "when_"), "unsupported");
}

TEST(Canonical, names_and_stars) {
  EXPECT_SAME_QUERY("SELECT id FROM t", "select `t`.`id` AS `id` from `t`");
  EXPECT_SAME_QUERY("SELECT shop.t.id FROM shop.t", "SELECT t.id FROM t");
  EXPECT_SAME_QUERY("SELECT x.id FROM t x", "select `x`.`id` AS `id` from `t` `x`");
  EXPECT_SAME_QUERY("SELECT t.id FROM t AS t", "SELECT id FROM t");
  EXPECT_SAME_QUERY("SELECT * FROM u", "SELECT u.id, u.t_id, u.x FROM u");
  EXPECT_SAME_QUERY("SELECT a + 1 FROM t", "select `t`.`a` + 1 AS `a + 1` from `t`");
  EXPECT_SAME_QUERY("SELECT (a) FROM t", "SELECT a FROM t");
  EXPECT_SAME_QUERY("SELECT 'x'", "select 'x' AS `x`");
  EXPECT_SAME_QUERY("SELECT vid FROM v", "select `v`.`vid` AS `vid` from `v`");
  EXPECT_OTHER_QUERY("SELECT id FROM t", "SELECT id AS j FROM t");
  EXPECT_OTHER_QUERY("SELECT a+1 FROM t", "SELECT a + 1 FROM t");  // the names differ
  EXPECT_OTHER_QUERY("SELECT ID FROM t", "SELECT id FROM t");
  // A view's column list names its items.
  EXPECT_EQ(query_key("SELECT id, a FROM t", std::vector<std::string>{"k", "l"}),
            query_key("select `t`.`id` AS `k`,`t`.`a` AS `l` from `t`"));
  // Over 64 characters, or ending in a blank: Name_exp_<position>.
  const std::string long_expr = "a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + a + 1";
  EXPECT_EQ(query_key("SELECT id, " + long_expr + " FROM t"),
            query_key("SELECT id, " + long_expr + " AS Name_exp_2 FROM t"));
}

TEST(Canonical, scopes) {
  EXPECT_SAME_QUERY("SELECT id, (SELECT COUNT(*) FROM u WHERE u.t_id = t.id) AS n FROM t",
                    "select `t`.`id` AS `id`,(select count(0) from `u` where `u`.`t_id` = `t`.`id`) AS `n` from `t`");
  EXPECT_SAME_QUERY("SELECT d.id FROM (SELECT id FROM t) AS d",
                    "select `d`.`id` AS `id` from (select `t`.`id` AS `id` from `t`) `d`");
  EXPECT_SAME_QUERY("WITH c (k) AS (SELECT id FROM t) SELECT k FROM c",
                    "with c(`k`) as (select `t`.`id` AS `k` from `t`)select `c`.`k` AS `k` from `c`");
  EXPECT_SAME_QUERY("SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.t_id = t.id)",
                    "select `t`.`id` AS `id` from `t` where exists(select 1 from `u` where `u`.`t_id` = `t`.`id` limit 1)");
  EXPECT_OTHER_QUERY("SELECT d.id FROM (SELECT id FROM t) AS d", "SELECT d.id FROM (SELECT id FROM u) AS d");
}

TEST(Canonical, joins) {
  EXPECT_SAME_QUERY("SELECT t.id FROM t, u", "SELECT t.id FROM t CROSS JOIN u");
  EXPECT_SAME_QUERY("SELECT t.id FROM t, u", "select `t`.`id` AS `id` from (`t` join `u`)");
  EXPECT_SAME_QUERY("SELECT t.id FROM u RIGHT JOIN t ON u.t_id = t.id",
                    "SELECT t.id FROM t LEFT OUTER JOIN u ON u.t_id = t.id");
  EXPECT_SAME_QUERY("SELECT id FROM t JOIN u USING (id)",
                    "select `t`.`id` AS `id` from (`t` join `u` on(`t`.`id` = `u`.`id`))");
  EXPECT_SAME_QUERY("SELECT id FROM t NATURAL JOIN u", "SELECT t.id FROM t JOIN u ON t.id = u.id");
  EXPECT_SAME_QUERY("SELECT t.id FROM t JOIN u ON u.t_id = t.id JOIN v ON v.vid = t.id",
                    "SELECT t.id FROM ((t JOIN u ON u.t_id = t.id) JOIN v ON v.vid = t.id)");
  EXPECT_OTHER_QUERY("SELECT t.id FROM t JOIN u ON u.t_id = t.id",
                     "SELECT t.id FROM t LEFT JOIN u ON u.t_id = t.id");
  EXPECT_OTHER_QUERY("SELECT t.id FROM t JOIN u ON u.t_id = t.id", "SELECT t.id FROM t STRAIGHT_JOIN u ON u.t_id = t.id");
}

TEST(Canonical, clauses) {
  EXPECT_SAME_QUERY("SELECT id FROM t LIMIT 5 OFFSET 2", "SELECT id FROM t LIMIT 2, 5");
  EXPECT_SAME_QUERY("SELECT id FROM t ORDER BY a ASC", "SELECT id FROM t ORDER BY a");
  EXPECT_OTHER_QUERY("SELECT id FROM t ORDER BY a DESC", "SELECT id FROM t ORDER BY a");
  EXPECT_SAME_QUERY("SELECT 1 AS one FROM DUAL", "SELECT 1 AS one");
  EXPECT_SAME_QUERY("SELECT ALL id FROM t", "SELECT id FROM t");
  EXPECT_SAME_QUERY("SELECT DISTINCTROW id FROM t", "SELECT DISTINCT id FROM t");
  EXPECT_SAME_QUERY("SELECT id FROM t WITH CHECK OPTION", "SELECT id FROM t WITH CASCADED CHECK OPTION");
  EXPECT_OTHER_QUERY("SELECT id FROM t WITH LOCAL CHECK OPTION", "SELECT id FROM t WITH CHECK OPTION");
  EXPECT_SAME_QUERY("SELECT SUM(a) OVER w FROM t WINDOW w AS (ORDER BY id)",
                    "SELECT SUM(a) OVER (ORDER BY id) AS `SUM(a) OVER w` FROM t");
  EXPECT_SAME_QUERY("SELECT GROUP_CONCAT(b) FROM t", "SELECT GROUP_CONCAT(b SEPARATOR ',') AS `GROUP_CONCAT(b)` FROM t");
  EXPECT_SAME_QUERY("SELECT COUNT(*) FROM t", "select count(0) AS `COUNT(*)` from `t`");
  EXPECT_OTHER_QUERY("SELECT id FROM t UNION SELECT id FROM u", "SELECT id FROM t UNION ALL SELECT id FROM u");
  // The second query's names are not the view's.
  EXPECT_SAME_QUERY("SELECT id FROM t UNION SELECT id AS z FROM u", "SELECT id FROM t UNION SELECT id FROM u");
}

TEST(Canonical, reasons) {
  EXPECT_EQ(query_reason("SELECT f(a) FROM t"), "unknown-function");
  EXPECT_EQ(query_reason("SELECT nosuch FROM t"), "unresolved-column");
  EXPECT_EQ(query_reason("SELECT t.nosuch FROM t"), "unresolved-column");
  EXPECT_EQ(query_reason("SELECT id FROM t JOIN u ON u.t_id = t.id"), "ambiguous-column");
  EXPECT_EQ(query_reason("SELECT * FROM missing"), "unknown-table");
  EXPECT_EQ(query_reason("SELECT a FROM missing, t"), "unknown-table");
  EXPECT_EQ(query_reason("SELECT a AS x FROM t ORDER BY x"), "unsupported");
  EXPECT_EQ(query_reason("SELECT * FROM t NATURAL JOIN u"), "unsupported");
  EXPECT_EQ(query_reason("SELECT @v"), "unsupported");
  EXPECT_EQ(query_reason("SELEC 1"), "syntax-error");
  EXPECT_EQ(query_reason("SELECT 1; DROP TABLE t"), "syntax-error");
  EXPECT_EQ(expr_reason("a > 0) OR (1"), "syntax-error");
  EXPECT_EQ(expr_reason("a FROM t"), "syntax-error");
  EXPECT_EQ(expr_reason("nosuch > 0"), "unresolved-column");
  // A qualified column of a table not in the catalog keeps its name.
  EXPECT_TRUE(query_key("SELECT m.id FROM missing m"));
}

// ---------------------------------------------------------------- partitioning

Canonical_result part_result(const std::string &text, const std::string &table = "p") {
  Canonical_catalog c = shop();
  c.tables.push_back({"p", {{"id", "int(11)"}, {"a", "int(11)"}, {"s", "varchar(10)"},
                            {"dt", "date"}, {"untyped", ""}}});
  Canonical_item it;
  it.kind = Canonical_kind::partitioning;
  it.text = text;
  it.table = table;
  return key_of(c, it);
}

std::optional<std::string> part_key(const std::string &text) { return part_result(text).key; }

std::string part_reason(const std::string &text, const std::string &table = "p") {
  const auto r = part_result(text, table);
  EXPECT_FALSE(r.key) << text;
  return r.reason;
}

#define EXPECT_SAME_PART(a, b)                    \
  do {                                            \
    const auto ka = part_key(a);                  \
    ASSERT_TRUE(ka) << (a);                       \
    EXPECT_EQ(ka, part_key(b)) << (a) << " / " << (b); \
  } while (0)
#define EXPECT_OTHER_PART(a, b)                   \
  do {                                            \
    const auto ka = part_key(a);                  \
    const auto kb = part_key(b);                  \
    ASSERT_TRUE(ka) << (a);                       \
    ASSERT_TRUE(kb) << (b);                       \
    EXPECT_NE(ka, kb) << (a) << " / " << (b);     \
  } while (0)

TEST(Canonical, partitioning_counts_and_types) {
  EXPECT_TRUE(part_key("PARTITION BY HASH (id)")->starts_with("p1:"));
  EXPECT_SAME_PART("PARTITION BY HASH (id)", "partition by hash(`ID`) PARTITIONS 1");
  EXPECT_SAME_PART("PARTITION BY HASH (id + 1) PARTITIONS 2",
                   "/*!50100 PARTITION BY HASH (`id` + 1)\nPARTITIONS 2 */");
  EXPECT_SAME_PART("PARTITION BY HASH (MOD(a, 7))", "PARTITION BY HASH (`a` MOD 7)");
  EXPECT_SAME_PART("PARTITION BY HASH (id) PARTITIONS 2 (PARTITION a, PARTITION B)",
                   "PARTITION BY HASH (`id`) (PARTITION `a` ENGINE = InnoDB, PARTITION `b` ENGINE = InnoDB)");
  EXPECT_SAME_PART("PARTITION BY SYSTEM_TIME", "PARTITION BY SYSTEM_TIME PARTITIONS 2");
  EXPECT_SAME_PART("PARTITION BY KEY ALGORITHM = 2 (a)", "PARTITION BY KEY (`a`)");
  EXPECT_SAME_PART("PARTITION BY KEY ALGORITHM = MYSQL55 (a)", "PARTITION BY KEY (a)");
  EXPECT_SAME_PART("PARTITION BY LINEAR KEY ALGORITHM = 1 (a)",
                   "PARTITION BY LINEAR KEY ALGORITHM = MYSQL51 (`a`)");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) SUBPARTITION BY HASH (a) SUBPARTITIONS 2 "
                   "(PARTITION p0 VALUES LESS THAN (5) (SUBPARTITION s0, SUBPARTITION s1))",
                   "PARTITION BY RANGE (id) SUBPARTITION BY HASH (a) "
                   "(PARTITION p0 VALUES LESS THAN (5) (SUBPARTITION `S0`, SUBPARTITION 's1'))");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) SUBPARTITION BY KEY (a) (PARTITION p0 VALUES LESS THAN (5))",
                   "PARTITION BY RANGE (id) SUBPARTITION BY KEY (a) SUBPARTITIONS 1 "
                   "(PARTITION p0 VALUES LESS THAN (5))");
  EXPECT_SAME_PART("PARTITION BY SYSTEM_TIME LIMIT 10 (PARTITION p0 HISTORY, PARTITION pn CURRENT)",
                   "PARTITION BY SYSTEM_TIME LIMIT 10 (PARTITION `p0` HISTORY ENGINE = InnoDB, "
                   "PARTITION `pn` CURRENT ENGINE = InnoDB)");

  EXPECT_OTHER_PART("PARTITION BY HASH (id) PARTITIONS 2", "PARTITION BY HASH (id) PARTITIONS 3");
  EXPECT_OTHER_PART("PARTITION BY HASH (id)", "PARTITION BY LINEAR HASH (id)");
  EXPECT_OTHER_PART("PARTITION BY HASH (id)", "PARTITION BY KEY (id)");
  EXPECT_OTHER_PART("PARTITION BY KEY (id, a)", "PARTITION BY KEY (a, id)");
  EXPECT_OTHER_PART("PARTITION BY KEY (a)", "PARTITION BY KEY ALGORITHM = CRC32C (a)");
  EXPECT_OTHER_PART("PARTITION BY HASH (id) (PARTITION a, PARTITION b)",
                    "PARTITION BY HASH (id) (PARTITION a, PARTITION c)");
  EXPECT_OTHER_PART("PARTITION BY SYSTEM_TIME LIMIT 10", "PARTITION BY SYSTEM_TIME LIMIT 10 AUTO");
  EXPECT_OTHER_PART("PARTITION BY RANGE (id) SUBPARTITION BY HASH (a) SUBPARTITIONS 2 "
                    "(PARTITION p0 VALUES LESS THAN (5))",
                    "PARTITION BY RANGE (id) SUBPARTITION BY HASH (a) SUBPARTITIONS 3 "
                    "(PARTITION p0 VALUES LESS THAN (5))");
}

TEST(Canonical, partitioning_values_and_options) {
  EXPECT_SAME_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (-5), "
                   "PARTITION p1 VALUES LESS THAN (5 + 6 * 2), PARTITION p2 VALUES LESS THAN (0040 DIV 2))",
                   "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (-5), "
                   "PARTITION p1 VALUES LESS THAN (17), PARTITION p2 VALUES LESS THAN (20))");
  EXPECT_SAME_PART("PARTITION BY RANGE (TO_DAYS(dt)) (PARTITION p0 VALUES LESS THAN (TO_DAYS('2000-02-29')), "
                   "PARTITION p1 VALUES LESS THAN (TO_SECONDS(DATE'2020-01-01')), "
                   "PARTITION p2 VALUES LESS THAN (MONTH('2020-12-01') + DAY('2020-01-31')))",
                   "PARTITION BY RANGE (to_days(`dt`)) (PARTITION p0 VALUES LESS THAN (730544), "
                   "PARTITION p1 VALUES LESS THAN (63745056000), PARTITION p2 VALUES LESS THAN (43))");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5), PARTITION p1 VALUES LESS THAN (MAXVALUE))",
                   "PARTITION BY RANGE (`id`) (PARTITION `p0` VALUES LESS THAN (5), PARTITION `p1` VALUES LESS THAN MAXVALUE)");
  EXPECT_SAME_PART("PARTITION BY LIST (a) (PARTITION p0 VALUES IN (3, NULL, 1), PARTITION p1 VALUES IN ((2), (4)))",
                   "PARTITION BY LIST (`a`) (PARTITION `p0` VALUES IN (NULL,3,1), PARTITION `p1` VALUES IN (2,4))");
  EXPECT_SAME_PART("PARTITION BY LIST (a) (p0 VALUES IN (1), PARTITION pd DEFAULT)",
                   "PARTITION BY LIST (a) (PARTITION P0 VALUES IN (1), PARTITION pd DEFAULT)");
  EXPECT_SAME_PART("PARTITION BY LIST COLUMNS (s) (PARTITION p0 VALUES IN ('a', 'b'))",
                   "PARTITION BY LIST COLUMNS (`s`) (PARTITION p0 VALUES IN (('a'), ('b')))");
  EXPECT_SAME_PART("PARTITION BY RANGE COLUMNS (a, s, dt) (PARTITION p0 VALUES LESS THAN (-1, '7', '2020-01-01'))",
                   "PARTITION BY RANGE COLUMNS (`a`, s, dt) (PARTITION p0 VALUES LESS THAN (- 1, '7', '2020-01-01'))");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) NODEGROUP 65535 MAX_ROWS 0)",
                   "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5))");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) NODEGROUP 65537)",
                   "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) NODEGROUP 1)");
  EXPECT_SAME_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) STORAGE ENGINE = InnoDB "
                   "COMMENT 'x' MAX_ROWS 0 MIN_ROWS = 2 TABLESPACE ts COMMENT = 'y')",
                   "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) MIN_ROWS = 2 COMMENT = 'y' "
                   "ENGINE = InnoDB)");

  EXPECT_OTHER_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (10))",
                    "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (11))");
  EXPECT_OTHER_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (10))",
                    "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN MAXVALUE)");
  EXPECT_OTHER_PART("PARTITION BY LIST (a) (PARTITION p0 VALUES IN (1, 3))",
                    "PARTITION BY LIST (a) (PARTITION p0 VALUES IN (3, 1))");
  EXPECT_OTHER_PART("PARTITION BY LIST COLUMNS (s) (PARTITION p0 VALUES IN ('a'))",
                    "PARTITION BY LIST COLUMNS (s) (PARTITION p0 VALUES IN ('A'))");
  EXPECT_OTHER_PART("PARTITION BY RANGE COLUMNS (a) (PARTITION p0 VALUES LESS THAN (1))",
                    "PARTITION BY RANGE COLUMNS (a) (PARTITION p0 VALUES LESS THAN (MAXVALUE))");
  EXPECT_OTHER_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) COMMENT 'x')",
                    "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) COMMENT 'X')");
  EXPECT_OTHER_PART("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) MAX_ROWS 10)",
                    "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) MIN_ROWS 10)");
}

TEST(Canonical, partitioning_reasons) {
  EXPECT_EQ(part_reason("PARTITION BY HASH (id)", "nosuch"), "unknown-table");
  EXPECT_EQ(part_reason("PARTITION BY KEY (id)", "nosuch"), "unknown-table");
  EXPECT_EQ(part_reason("PARTITION BY KEY (nosuch)"), "unresolved-column");
  EXPECT_EQ(part_reason("PARTITION BY HASH (nosuch)"), "unresolved-column");
  EXPECT_EQ(part_reason("PARTITION BY HASH (nosuch_fn(id))"), "unknown-function");
  EXPECT_EQ(part_reason("HASH (id)"), "syntax-error");
  EXPECT_EQ(part_reason("ENGINE = InnoDB PARTITION BY HASH (id)"), "syntax-error");
  EXPECT_EQ(part_reason("PARTITION BY HASH (id) AS SELECT 1"), "syntax-error");
  EXPECT_EQ(part_reason("PARTITION BY HASH (id); PARTITION BY HASH (id)"), "syntax-error");
  // SYSTEM_TIME INTERVAL: STARTS is written back in the reading session's
  // time zone; without it the server takes the time of the CREATE.
  EXPECT_EQ(part_reason("PARTITION BY SYSTEM_TIME INTERVAL 1 DAY"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY SYSTEM_TIME INTERVAL 1 DAY STARTS TIMESTAMP'2020-01-01 00:00:00'"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (UNIX_TIMESTAMP('2020-01-01')))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (TO_DAYS('2020-02-30')))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (TO_DAYS(TIME'2020-01-01 10:00:00')))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (TO_SECONDS(DATE'2020-01-01 10:00:00')))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY LIST (a) (PARTITION p0 VALUES IN (MAXVALUE))"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (99999999999999999999))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) DATA DIRECTORY = '/x')"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (5) `page_compressed` = 1)"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) SUBPARTITION BY HASH (a) "
                        "(PARTITION p0 VALUES LESS THAN (5) COMMENT 'x' (SUBPARTITION s0))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (untyped) (PARTITION p0 VALUES LESS THAN (5))"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (s) (PARTITION p0 VALUES LESS THAN (_latin1'a'))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (dt) (PARTITION p0 VALUES LESS THAN (DATE'2020-01-01'))"),
            "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (dt) INTERVAL 1 DAY"), "unsupported");
  // The server takes only a number for an integer column, a string for others.
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (s) (PARTITION p0 VALUES LESS THAN (7))"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (dt) (PARTITION p0 VALUES LESS THAN (20200101))"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE COLUMNS (a) (PARTITION p0 VALUES LESS THAN ('7'))"), "unsupported");
  EXPECT_EQ(part_reason("PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN "
                        "((2147483648 * 2147483648) + (2147483648 * 2147483648)))"),
            "unsupported");
  // A RANGE COLUMNS string for a column without a type is its value either way.
  EXPECT_TRUE(part_key("PARTITION BY RANGE COLUMNS (untyped) (PARTITION p0 VALUES LESS THAN ('5'))"));
}

TEST(Canonical, request_and_answer) {
  Canonical_request r;
  std::string error;
  const std::string request = R"J({"format": 1, "database": "shop",
      "tables": [{"name": "t", "columns": [{"name": "id", "column_type": "int(11)"}, {"name": "a"}]}],
      "views": [{"name": "v", "columns": ["k"], "definition": "SELECT id FROM t"}],
      "routines": [{"name": "f", "kind": "function"}, {"name": "p", "kind": "procedure"}],
      "items": [{"id": "1", "kind": "query", "text": "SELECT id FROM t", "columns": null},
                {"id": "2", "kind": "expression", "table": "t", "text": "nosuch = 1"}]})J";
  ASSERT_TRUE(parse_canonical_request(request, &r, &error)) << error;
  EXPECT_EQ(r.catalog.database, "shop");
  ASSERT_EQ(r.catalog.tables.size(), 1u);
  EXPECT_EQ(r.catalog.tables[0].columns[0].column_type, "int(11)");
  EXPECT_EQ(r.catalog.views[0].columns, std::vector<std::string>{"k"});
  EXPECT_EQ(r.catalog.functions, std::vector<std::string>{"f"});
  ASSERT_EQ(r.items.size(), 2u);
  EXPECT_FALSE(r.items[0].columns);
  std::vector<Canonical_result> results;
  for (const auto &it : r.items) results.push_back(key_of(r.catalog, it));
  rapidjson::Document d;
  const std::string json = canonical_json(results);
  d.Parse(json.data(), json.size());
  ASSERT_FALSE(d.HasParseError());
  EXPECT_EQ(d["format"].GetInt(), 1);
  EXPECT_TRUE(d["items"][0]["key"].IsString());
  EXPECT_TRUE(d["items"][0]["reason"].IsNull());
  EXPECT_TRUE(d["items"][1]["key"].IsNull());
  EXPECT_STREQ(d["items"][1]["reason"].GetString(), "unresolved-column");

  EXPECT_FALSE(parse_canonical_request(R"({"format": 2, "items": []})", &r, &error));
  EXPECT_FALSE(parse_canonical_request(R"({"format": 1, "items": [{"id": "1", "kind": "view", "text": "x"}]})", &r, &error));
  EXPECT_FALSE(parse_canonical_request("[]", &r, &error));
}

}  // namespace
}  // namespace mdbls
