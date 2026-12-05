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

// Completion scenarios: a cursor position (| in the text) and what must and
// must not be offered there.

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "mdbls/completion.h"
#include "mdbls/keywords.h"
#include "mdbls/outline.h"
#include "mdbparse.h"

namespace mdbls {

namespace {

const char *const k_schema = R"(
CREATE DATABASE sakila;
USE sakila;
CREATE TABLE actor (actor_id INT NOT NULL, first_name VARCHAR(45), last_name VARCHAR(45),
  PRIMARY KEY (actor_id));
CREATE TABLE film (film_id INT NOT NULL, title VARCHAR(100) COMMENT 'the title', actor_id INT);
CREATE TABLE `order` (id INT, `the total` DECIMAL(10,2));
CREATE VIEW film_list (fid, ftitle) AS SELECT film_id, title FROM film;
CREATE PROCEDURE refresh_all(IN since DATE) SELECT 1;
CREATE FUNCTION film_count(a INT) RETURNS INT RETURN 1;
)";

struct Result {
  Completion_list list;
  std::string text;
  uint32_t cursor = 0;

  std::vector<std::string> labels(std::optional<Completion_kind> kind = std::nullopt) const {
    std::vector<std::string> out;
    for (const auto &it : list.items) {
      if (!kind || it.kind == *kind) out.push_back(it.label);
    }
    return out;
  }
  bool has(const std::string &label) const {
    const auto l = labels();
    return std::find(l.begin(), l.end(), label) != l.end();
  }
  const Completion_item *item(const std::string &label) const {
    for (const auto &it : list.items) {
      if (it.label == label) return &it;
    }
    return nullptr;
  }
};

// Completes at the '|' in `sql`, which follows the schema above.
Result complete_at(const std::string &sql, bool with_schema = true, size_t max_items = 2000,
                   bool snippets = false, size_t line_width = 80, bool upper_case_keywords = true,
                   const std::string &indent = "", bool indent_clauses = true, bool add_tables = true) {
  static Parser_pool pool(2);
  Result r;
  r.text = (with_schema ? std::string(k_schema) : std::string()) + sql;
  const size_t bar = r.text.find('|');
  EXPECT_NE(bar, std::string::npos) << "no | in " << sql;
  r.text.erase(bar, 1);
  r.cursor = static_cast<uint32_t>(bar);
  const auto index = Statement_index::build(r.text);
  auto outline = std::make_shared<Outline>(build_outline(r.text, index, pool));
  Catalog_view view;
  view.add({std::shared_ptr<const Catalog>(outline, &outline->catalog), Layer_kind::document, {}});
  const auto at = statement_at(index, r.cursor);
  view.set_current_schema(schema_in_use(r.text, index, at ? *at : index.find(r.cursor)));
  Parser_cache cache;
  Completion_options o;
  o.max_items = max_items;
  o.snippets = snippets;
  o.line_width = line_width;
  o.upper_case_keywords = upper_case_keywords;
  o.indent = indent;
  o.indent_clauses = o.indent_routine_clauses = indent_clauses;
  o.add_tables = add_tables;
  r.list = complete(r.text, index, r.cursor, view, cache, o);
  return r;
}

std::vector<std::string> sorted(std::vector<std::string> v) {
  std::sort(v.begin(), v.end());
  return v;
}

}  // namespace

TEST(Completion, columns_of_an_alias) {
  const auto r = complete_at("SELECT a.| FROM actor a JOIN film f ON f.actor_id = a.actor_id;");
  EXPECT_EQ(r.list.context, Name_kind::column);
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"actor_id", "first_name", "last_name"}));
  const auto *it = r.item("actor_id");
  ASSERT_NE(it, nullptr);
  EXPECT_EQ(it->detail, "INT NOT NULL");
}

TEST(Completion, columns_of_a_table_name_used_as_qualifier) {
  const auto r = complete_at("SELECT film.| FROM film");
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"actor_id", "film_id", "title"}));
}

TEST(Completion, select_list_offers_columns_then_functions_and_keywords) {
  const auto r = complete_at("SELECT | FROM film;");
  EXPECT_EQ(r.list.context, Name_kind::column);
  ASSERT_GE(r.list.items.size(), 3u);
  EXPECT_EQ(sorted({r.list.items[0].label, r.list.items[1].label, r.list.items[2].label}),
            (std::vector<std::string>{"actor_id", "film_id", "title"}));
  EXPECT_TRUE(r.has("CONCAT"));
  EXPECT_TRUE(r.has("film_count"));  // a stored function
  EXPECT_TRUE(r.has("DISTINCT"));
  EXPECT_FALSE(r.has("refresh_all"));  // a procedure is not called here
}

TEST(Completion, tables_after_from) {
  const auto r = complete_at("SELECT * FROM |");
  EXPECT_EQ(r.list.context, Name_kind::table);
  for (const char *t : {"actor", "film", "order", "film_list", "sakila"}) {
    EXPECT_TRUE(r.has(t)) << t;
  }
  EXPECT_FALSE(r.has("title"));
  EXPECT_EQ(r.item("order")->insert_text, "`order`");
  EXPECT_EQ(r.item("film_list")->kind, Completion_kind::view);
}

TEST(Completion, prefix_filters_and_sets_the_replace_range) {
  const auto r = complete_at("SELECT * FROM fi|");
  EXPECT_EQ(r.list.prefix, "fi");
  EXPECT_EQ(r.list.replace_begin, r.cursor - 2);
  EXPECT_EQ(r.list.replace_end, r.cursor);
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"film", "film_list"}));
}

TEST(Completion, inside_backticks) {
  const auto r = complete_at("SELECT * FROM `fil|");
  EXPECT_EQ(r.list.prefix, "fil");
  EXPECT_EQ(r.list.replace_begin, r.cursor - 4);
  ASSERT_NE(r.item("film"), nullptr);
  EXPECT_EQ(r.item("film")->insert_text, "`film`");
}

TEST(Completion, inside_closed_backticks) {
  const auto r = complete_at("SELECT * FROM `fil|`");
  EXPECT_EQ(r.list.replace_begin, r.cursor - 4);
  EXPECT_EQ(r.list.replace_end, r.cursor + 1);  // the closing backtick too
  EXPECT_EQ(r.item("film")->insert_text, "`film`");
}

TEST(Completion, qualified_table) {
  const auto r = complete_at("SELECT * FROM sakila.|");
  EXPECT_EQ(r.list.context, Name_kind::table);
  EXPECT_TRUE(r.has("actor"));
  EXPECT_FALSE(r.has("sakila"));
}

TEST(Completion, where_clause_columns) {
  const auto r = complete_at("SELECT * FROM actor WHERE |");
  EXPECT_EQ(r.list.context, Name_kind::column);
  EXPECT_TRUE(r.has("first_name"));
  EXPECT_FALSE(r.has("title"));
  EXPECT_TRUE(r.has("NOT"));
}

TEST(Completion, join_condition) {
  const auto r = complete_at("SELECT * FROM actor a JOIN film f ON f.|");
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"actor_id", "film_id", "title"}));
}

TEST(Completion, insert_column_list_while_typing) {
  const auto r = complete_at("INSERT INTO film (|");
  EXPECT_EQ(r.list.context, Name_kind::column);
  EXPECT_TRUE(r.has("title"));
  EXPECT_FALSE(r.has("first_name"));
}

TEST(Completion, insert_column_list_in_a_complete_statement) {
  const auto r = complete_at("INSERT INTO film (title, |) VALUES (1, 2);");
  EXPECT_TRUE(r.has("film_id"));
  EXPECT_FALSE(r.has("first_name"));
}

TEST(Completion, update_set) {
  const auto r = complete_at("UPDATE film SET |");
  EXPECT_EQ(r.list.context, Name_kind::column);
  EXPECT_TRUE(r.has("title"));
}

TEST(Completion, delete_where) {
  const auto r = complete_at("DELETE FROM film WHERE t|");
  EXPECT_EQ(r.labels(Completion_kind::column), (std::vector<std::string>{"title"}));
}

TEST(Completion, use_offers_schemas) {
  const auto r = complete_at("USE |");
  EXPECT_EQ(r.list.context, Name_kind::schema);
  EXPECT_EQ(r.labels(Completion_kind::schema), (std::vector<std::string>{"sakila"}));
}

TEST(Completion, call_offers_procedures) {
  const auto r = complete_at("CALL |");
  EXPECT_EQ(r.list.context, Name_kind::routine);
  EXPECT_TRUE(r.has("refresh_all"));
  EXPECT_FALSE(r.has("film_count"));
}

TEST(Completion, derived_table_columns) {
  const auto r = complete_at("SELECT d.| FROM (SELECT title AS x, film_id FROM film) d");
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"film_id", "x"}));
}

TEST(Completion, common_table_expression) {
  const auto r = complete_at("WITH c AS (SELECT title FROM film) SELECT c.| FROM c");
  EXPECT_EQ(r.labels(), (std::vector<std::string>{"title"}));
  const auto t = complete_at("WITH c AS (SELECT title FROM film) SELECT * FROM |");
  EXPECT_TRUE(t.has("c"));
}

TEST(Completion, order_by_offers_select_aliases) {
  const auto r = complete_at("SELECT title AS t FROM film ORDER BY |");
  EXPECT_TRUE(r.has("t"));
  EXPECT_TRUE(r.has("film_id"));
}

TEST(Completion, view_with_column_list) {
  const auto r = complete_at("SELECT v.| FROM film_list v");
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"fid", "ftitle"}));
}

TEST(Completion, functions_by_prefix) {
  const auto r = complete_at("SELECT conc|");
  EXPECT_TRUE(r.has("CONCAT"));
  EXPECT_TRUE(r.has("CONCAT_WS"));
  const auto *c = r.item("CONCAT");
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->kind, Completion_kind::function);
  EXPECT_EQ(c->detail, "CONCAT(str1,str2,...)");
  EXPECT_NE(c->documentation.find("concatenating"), std::string::npos);
}

TEST(Completion, statement_start_keywords) {
  const auto r = complete_at("SEL|", false);
  EXPECT_TRUE(r.has("SELECT"));
  EXPECT_FALSE(r.has("FROM"));
  const auto e = complete_at("|", false);
  for (const char *k : {"SELECT", "INSERT", "CREATE", "ALTER", "WITH", "CALL"}) {
    EXPECT_TRUE(e.has(k)) << k;
  }
}

TEST(Completion, after_a_complete_query) {
  const auto r = complete_at("SELECT * FROM film |");
  for (const char *k : {"WHERE", "JOIN", "ORDER", "GROUP", "LIMIT"}) {
    EXPECT_TRUE(r.has(k)) << k;
  }
  // Non-reserved keywords that would only be an alias here are left out.
  EXPECT_FALSE(r.has("STATUS"));
  EXPECT_FALSE(r.has("COMMENT"));
}

TEST(Completion, predicate_keywords) {
  const auto r = complete_at("SELECT * FROM film WHERE title |");
  for (const char *k : {"LIKE", "IN", "IS", "BETWEEN", "NOT"}) {
    EXPECT_TRUE(r.has(k)) << k;
  }
}

TEST(Completion, own_columns_in_create_table_keys) {
  const auto r = complete_at("CREATE TABLE t (id INT, name TEXT, KEY (|))", false);
  EXPECT_EQ(sorted(r.labels(Completion_kind::column)), (std::vector<std::string>{"id", "name"}));
}

TEST(Completion, column_definitions_get_no_names) {
  const auto r = complete_at("CREATE TABLE t2 (|");
  EXPECT_TRUE(r.labels(Completion_kind::column).empty());
  EXPECT_TRUE(r.labels(Completion_kind::table).empty());
}

TEST(Completion, alter_table_columns) {
  const auto r = complete_at("ALTER TABLE film DROP COLUMN |");
  EXPECT_TRUE(r.has("title"));
  EXPECT_FALSE(r.has("first_name"));
}

TEST(Completion, trigger_new_and_old) {
  const auto r = complete_at(
      "CREATE TRIGGER tr BEFORE INSERT ON film FOR EACH ROW SET NEW.title = OLD.|");
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"actor_id", "film_id", "title"}));
}

TEST(Completion, nothing_in_strings_or_comments) {
  EXPECT_TRUE(complete_at("SELECT * FROM film WHERE title = 'ab|").list.items.empty());
  EXPECT_TRUE(complete_at("SELECT * FROM film -- a comm|").list.items.empty());
  EXPECT_TRUE(complete_at("SELECT * FROM film /* a comm|").list.items.empty());
  EXPECT_TRUE(complete_at("SELECT 12|").list.items.empty());
}

TEST(Completion, subquery_sees_inner_and_outer_tables) {
  const auto r = complete_at("SELECT * FROM actor WHERE actor_id IN (SELECT | FROM film)");
  EXPECT_TRUE(r.has("title"));
  EXPECT_TRUE(r.has("first_name"));
  // the inner query's columns first
  const auto cols = r.labels(Completion_kind::column);
  ASSERT_FALSE(cols.empty());
}

TEST(Completion, routine_variables) {
  const auto r = complete_at(
      "DELIMITER //\n"
      "CREATE PROCEDURE p(IN since DATE)\n"
      "BEGIN\n"
      "  DECLARE total INT DEFAULT 0;\n"
      "  SELECT | FROM film;\n"
      "END//\n");
  ASSERT_NE(r.item("total"), nullptr);
  EXPECT_EQ(r.item("total")->kind, Completion_kind::variable);
  EXPECT_NE(r.item("since"), nullptr);
}

TEST(Completion, statement_start_in_a_routine_body) {
  const std::string body =
      "DELIMITER //\n"
      "CREATE PROCEDURE p()\n"
      "BEGIN\n"
      "  DECLARE v INT;\n"
      "  SELECT COUNT(*) INTO v FROM film;\n"
      "  @@\n"
      "END//\n";
  auto at = [&](const std::string &cursor) {
    std::string t = body;
    t.replace(t.find("@@"), 2, cursor);
    return complete_at(t);
  };
  const auto start = at("|");
  EXPECT_TRUE(start.has("IF"));
  EXPECT_TRUE(start.has("SET"));
  EXPECT_TRUE(start.labels(Completion_kind::column).empty());
  // SELECT ... INTO v names a variable, not a table.
  const auto var = at("IF |");
  ASSERT_NE(var.item("v"), nullptr);
  EXPECT_EQ(var.item("v")->kind, Completion_kind::variable);
  const auto aliases = var.labels(Completion_kind::alias);
  EXPECT_EQ(aliases, (std::vector<std::string>{"film"}));
  EXPECT_FALSE(start.has("PARSE_VCOL_EXPR"));  // the server's own, never typed
}

TEST(Completion, quoted_column_names) {
  const auto r = complete_at("SELECT o.| FROM `order` o");
  ASSERT_NE(r.item("the total"), nullptr);
  EXPECT_EQ(r.item("the total")->insert_text, "`the total`");
}

TEST(Completion, unterminated_statement_at_the_end) {
  const auto r = complete_at("SELECT * FROM film WHERE |   ");
  EXPECT_TRUE(r.has("title"));
}

TEST(Completion, max_items_marks_the_list_incomplete) {
  const auto r = complete_at("SELECT |", true, 20);
  EXPECT_EQ(r.list.items.size(), 20u);
  EXPECT_TRUE(r.list.incomplete);
}

TEST(Keywords, spellings_and_reserved_words) {
  EXPECT_EQ(keyword_spellings(grammar::symbol("SELECT_SYM")),
            (std::vector<std::string_view>{"SELECT"}));
  EXPECT_TRUE(is_nonreserved_keyword(grammar::symbol("STATUS_SYM")));
  EXPECT_FALSE(is_nonreserved_keyword(grammar::symbol("SELECT_SYM")));
  EXPECT_TRUE(needs_quoting("order"));
  EXPECT_TRUE(needs_quoting("the total"));
  EXPECT_TRUE(needs_quoting("123"));
  EXPECT_FALSE(needs_quoting("status"));
  EXPECT_FALSE(needs_quoting("film_2"));
  EXPECT_EQ(quote_identifier("a`b"), "`a``b`");
}

TEST(Keywords, builtin_functions) {
  const auto *f = builtin_function("concat");
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(f->forms, "CONCAT(str1,str2,...)");
  const auto params = call_form_parameters("DATE_FORMAT(date, format[, locale])");
  ASSERT_EQ(params.size(), 2u);
  const std::string_view form = "DATE_FORMAT(date, format[, locale])";
  EXPECT_EQ(form.substr(params[0].first, params[0].second - params[0].first), "date");
  EXPECT_EQ(form.substr(params[1].first, params[1].second - params[1].first), "format[, locale]");
  EXPECT_TRUE(call_form_parameters("NOW()").empty());
}

TEST(Keywords, expected_after_a_complete_statement) {
  Parser_cache cache;
  mdbp_parser *p = cache.get("", k_default_version_id);
  const auto e = expected_after(p, "SELECT 1 FROM t");
  ASSERT_TRUE(e.has_value());
  EXPECT_NE(std::find(e->begin(), e->end(), grammar::symbol("WHERE")), e->end());
  // A syntax error before the end: nothing known.
  EXPECT_FALSE(expected_after(p, "SELECT FROM WHERE x").has_value());
}

namespace {

// Two related tables and one on its own, and no USE: no schema is current.
const char *const k_fk_schema = R"(
CREATE TABLE test_schema.t1 (id INT PRIMARY KEY, name VARCHAR(10));
CREATE TABLE test_schema.t2 (id INT PRIMARY KEY, t1_id INT,
  FOREIGN KEY (t1_id) REFERENCES test_schema.t1 (id));
CREATE TABLE test_schema.t3 (x INT);
CREATE TABLE other.o1 (x INT);
)";

// The statement after picking `label` at the cursor: its insert and its
// additional edits applied.
std::string pick(const Result &r, const std::string &label) {
  const Completion_item *it = r.item(label);
  EXPECT_NE(it, nullptr) << label;
  if (it == nullptr) return {};
  // In order; the item's own text goes before what is added at the same
  // place (the FROM clause after the select list it ends).
  std::vector<Text_edit> edits{{r.list.replace_begin, r.list.replace_end, it->insert_text}};
  edits.insert(edits.end(), it->additional_edits.begin(), it->additional_edits.end());
  std::stable_sort(edits.begin(), edits.end(),
                   [](const Text_edit &x, const Text_edit &y) { return x.begin < y.begin; });
  const std::string text = apply_edits(r.text, edits);
  // The statement the cursor was in: from the last line of DDL on.
  const size_t from = text.rfind(";\n", r.list.replace_begin);
  return text.substr(from == std::string::npos ? 0 : from + 2);
}

std::vector<std::string> first_labels(const Result &r, size_t n) {
  std::vector<std::string> out;
  for (size_t k = 0; k < r.list.items.size() && k < n; ++k) out.push_back(r.list.items[k].label);
  return out;
}

}  // namespace

TEST(Completion, select_with_nothing_to_take_columns_from_offers_schemas) {
  const auto r = complete_at(std::string(k_fk_schema) + "SELECT |;", false);
  EXPECT_EQ(first_labels(r, 2), (std::vector<std::string>{"other", "test_schema"}));
  const auto *it = r.item("test_schema");
  ASSERT_NE(it, nullptr);
  EXPECT_EQ(it->insert_text, "test_schema.");
  EXPECT_TRUE(it->retrigger);
}

TEST(Completion, a_schema_then_its_tables) {
  const auto r = complete_at(std::string(k_fk_schema) + "SELECT test_schema.|;", false);
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"t1", "t2", "t3"}));
  EXPECT_EQ(r.item("t1")->insert_text, "t1.");
  EXPECT_TRUE(r.item("t1")->retrigger);
}

TEST(Completion, a_column_brings_its_table_into_from) {
  const auto r = complete_at(std::string(k_fk_schema) + "SELECT test_schema.t1.|;", false);
  EXPECT_EQ(sorted(r.labels()), (std::vector<std::string>{"id", "name"}));
  EXPECT_EQ(pick(r, "id"), "SELECT t.id\n  FROM test_schema.t1 AS t;");
}

TEST(Completion, after_a_comma_the_columns_in_scope_then_related_tables) {
  const auto r =
      complete_at(std::string(k_fk_schema) + "SELECT t.id, | FROM test_schema.t1 AS t;", false);
  EXPECT_EQ(first_labels(r, 2), (std::vector<std::string>{"t.id", "t.name"}));
  EXPECT_EQ(r.item("t.name")->insert_text, "t.name");
  // t2 has a foreign key to t1: before t3.
  const auto labels = r.labels();
  const auto t2 = std::find(labels.begin(), labels.end(), "t2");
  const auto t3 = std::find(labels.begin(), labels.end(), "t3");
  ASSERT_NE(t2, labels.end());
  ASSERT_NE(t3, labels.end());
  EXPECT_LT(t2, t3);
  EXPECT_FALSE(r.has("t1"));  // in scope already
  EXPECT_FALSE(r.has("o1"));  // another schema
  // No schema is current: the table goes in with its schema.
  EXPECT_EQ(r.item("t2")->insert_text, "test_schema.t2.");
  EXPECT_TRUE(r.item("t2")->retrigger);
}

TEST(Completion, a_from_clause_right_after_the_column_is_part_of_its_snippet) {
  // An insert where the column's own text ends would be applied before
  // it: with snippets, it is the column's text, the caret after the name.
  const auto r = complete_at(std::string(k_fk_schema) + "SELECT test_schema.t1.|;", false, 2000, true);
  const auto *id = r.item("id");
  ASSERT_NE(id, nullptr);
  EXPECT_TRUE(id->snippet);
  EXPECT_EQ(id->insert_text, "id$0\n  FROM test_schema.t1 AS t");
  ASSERT_EQ(id->additional_edits.size(), 1u);
  EXPECT_EQ(id->additional_edits[0].text, "t.");
  // Not at the end of the select list: an additional edit as before.
  const auto m = complete_at(std::string(k_fk_schema) + "SELECT test_schema.t1.|, 1;", false, 2000, true);
  EXPECT_FALSE(m.item("id")->snippet);
  EXPECT_EQ(pick(m, "id"), "SELECT t.id, 1\n  FROM test_schema.t1 AS t;");
}

TEST(Completion, a_second_table_is_joined_on_its_foreign_key) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT t.id, test_schema.t2.| FROM test_schema.t1 AS t;", false);
  EXPECT_EQ(pick(r, "t1_id"),
            "SELECT t.id, t2.t1_id FROM test_schema.t1 AS t\n"
            "  LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;");
}

TEST(Completion, the_foreign_key_may_point_the_other_way) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT x.id, test_schema.t1.| FROM test_schema.t2 AS x;", false);
  EXPECT_EQ(pick(r, "name"),
            "SELECT x.id, t.name FROM test_schema.t2 AS x\n"
            "  LEFT OUTER JOIN test_schema.t1 AS t ON x.t1_id = t.id;");
}

TEST(Completion, n_m_tables_are_joined_through_the_table_linking_them) {
  const std::string schema = R"(
CREATE TABLE school.student (id INT PRIMARY KEY, name VARCHAR(40));
CREATE TABLE school.course (id INT PRIMARY KEY, title VARCHAR(40));
CREATE TABLE school.enrollment (student_id INT, course_id INT,
  FOREIGN KEY (student_id) REFERENCES school.student (id),
  FOREIGN KEY (course_id) REFERENCES school.course (id));
)";
  const auto r = complete_at(schema + "SELECT s.name, school.course.| FROM school.student AS s;", false);
  EXPECT_EQ(pick(r, "title"),
            "SELECT s.name, c.title FROM school.student AS s\n"
            "  LEFT OUTER JOIN school.enrollment AS e ON e.student_id = s.id\n"
            "  LEFT OUTER JOIN school.course AS c ON e.course_id = c.id;");
  // The link table's alias does not take the new table's.
  const auto t = complete_at(schema + "SELECT x.name, school.enrollment.| FROM school.student AS x;", false);
  EXPECT_EQ(pick(t, "course_id"),
            "SELECT x.name, e.course_id FROM school.student AS x\n"
            "  LEFT OUTER JOIN school.enrollment AS e ON e.student_id = x.id;");
}

TEST(Completion, n_m_tables_stay_on_one_line_without_a_width) {
  const std::string schema = R"(
CREATE TABLE school.student (id INT PRIMARY KEY, name VARCHAR(40));
CREATE TABLE school.course (id INT PRIMARY KEY, title VARCHAR(40));
CREATE TABLE school.enrollment (student_id INT, course_id INT,
  FOREIGN KEY (student_id) REFERENCES school.student (id),
  FOREIGN KEY (course_id) REFERENCES school.course (id));
)";
  const auto r =
      complete_at(schema + "SELECT s.name, school.course.| FROM school.student AS s;", false, 2000, false, 0);
  EXPECT_EQ(pick(r, "title"),
            "SELECT s.name, c.title FROM school.student AS s "
            "LEFT OUTER JOIN school.enrollment AS e ON e.student_id = s.id "
            "LEFT OUTER JOIN school.course AS c ON e.course_id = c.id;");
}

TEST(Completion, a_table_with_no_foreign_key_is_cross_joined) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT t.id, test_schema.t3.| FROM test_schema.t1 AS t;", false);
  EXPECT_EQ(pick(r, "x"),
            "SELECT t.id, t2.x FROM test_schema.t1 AS t CROSS JOIN test_schema.t3 AS t2;");
}

TEST(Completion, a_table_in_scope_is_named_by_its_alias) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT test_schema.t1.| FROM test_schema.t1 AS t;", false);
  EXPECT_EQ(pick(r, "name"), "SELECT t.name FROM test_schema.t1 AS t;");
}

TEST(Completion, with_a_current_schema_its_tables_come_first_unqualified) {
  const auto r = complete_at(std::string(k_fk_schema) + "USE test_schema;\nSELECT |;", false);
  EXPECT_EQ(first_labels(r, 3), (std::vector<std::string>{"t1", "t2", "t3"}));
  EXPECT_EQ(r.item("t1")->insert_text, "t1.");
  EXPECT_TRUE(r.has("other"));
  const auto c = complete_at(std::string(k_fk_schema) + "USE test_schema;\nSELECT t1.|;", false);
  EXPECT_EQ(pick(c, "id"), "SELECT t.id\n  FROM t1 AS t;");
}

TEST(Completion, a_table_is_not_added_where_the_rest_of_the_statement_is_unknown) {
  // The statement does not parse whole: where FROM would go is unknown.
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT test_schema.t1.| FROM WHERE;", false);
  EXPECT_TRUE(r.has("id"));
  EXPECT_TRUE(r.item("id")->additional_edits.empty());
}

TEST(Completion, a_statement_on_several_lines_gets_its_clauses_on_lines_of_their_own) {
  // FROM one level deeper than the statement's first line, as the
  // formatter puts clauses; at its indentation without indentClauses; a
  // JOIN one level deeper than FROM.
  const std::string sql = std::string(k_fk_schema) + "  SELECT 1,\n    test_schema.t1.|;";
  EXPECT_EQ(pick(complete_at(sql, false), "id"), "  SELECT 1,\n    t.id\n    FROM test_schema.t1 AS t;");
  EXPECT_EQ(pick(complete_at(sql, false, 2000, false, 80, true, "", false), "id"),
            "  SELECT 1,\n    t.id\n  FROM test_schema.t1 AS t;");
  // A subquery's FROM goes at its SELECT line's indentation.
  const auto s = complete_at(std::string(k_fk_schema) + "SELECT *\n  FROM x\n  WHERE a IN (\n    SELECT test_schema.t1.|\n  );",
                             false);
  EXPECT_EQ(pick(s, "id"), "SELECT *\n  FROM x\n  WHERE a IN (\n    SELECT t.id\n    FROM test_schema.t1 AS t\n  );");
  const auto j = complete_at(
      std::string(k_fk_schema) + "SELECT t.id,\n       test_schema.t2.|\n  FROM test_schema.t1 AS t;", false);
  EXPECT_EQ(pick(j, "t1_id"),
            "SELECT t.id,\n       t2.t1_id\n  FROM test_schema.t1 AS t\n"
            "    LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;");
  // Joins on lines of their own already: at the last one's indentation.
  const auto k = complete_at(std::string(k_fk_schema) +
                                 "SELECT t.id, test_schema.t2.|\nFROM test_schema.t1 AS t\n"
                                 "    CROSS JOIN test_schema.t3 AS z;",
                             false);
  EXPECT_EQ(pick(k, "t1_id"),
            "SELECT t.id, t2.t1_id\nFROM test_schema.t1 AS t\n    CROSS JOIN test_schema.t3 AS z\n"
            "    LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;");
}

TEST(Completion, a_from_starts_a_line_of_its_own_and_can_be_left_out) {
  const std::string sql = std::string(k_fk_schema) + "SELECT test_schema.t1.|;";
  EXPECT_EQ(pick(complete_at(sql, false, 2000, false, 80, true, "", false), "id"),
            "SELECT t.id\nFROM test_schema.t1 AS t;");
  // Where the formatter puts the clauses of EXPLAIN and CREATE TABLE ... AS
  // too.
  EXPECT_EQ(pick(complete_at(std::string(k_fk_schema) + "EXPLAIN SELECT test_schema.t1.|;", false), "id"),
            "EXPLAIN SELECT t.id\n  FROM test_schema.t1 AS t;");
  EXPECT_EQ(pick(complete_at(std::string(k_fk_schema) + "CREATE TABLE c AS SELECT test_schema.t1.|;", false), "id"),
            "CREATE TABLE c AS SELECT t.id\n  FROM test_schema.t1 AS t;");
  // Without adding tables, the column comes as it is, and no table to join.
  const auto r = complete_at(sql, false, 2000, false, 80, true, "", true, false);
  ASSERT_TRUE(r.has("id"));
  EXPECT_TRUE(r.item("id")->additional_edits.empty());
  const auto j = complete_at(std::string(k_fk_schema) + "SELECT t.id, | FROM test_schema.t1 AS t;", false, 2000,
                             false, 80, true, "", true, false);
  EXPECT_FALSE(j.has("t2"));
  EXPECT_TRUE(complete_at(std::string(k_fk_schema) + "SELECT t.id, | FROM test_schema.t1 AS t;", false).has("t2"));
}

TEST(Completion, the_indentation_setting_sets_one_level) {
  const std::string sql = std::string(k_fk_schema) + "SELECT t.id,\n  test_schema.t2.|\nFROM test_schema.t1 AS t;";
  const std::string joined = "LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;";
  EXPECT_EQ(pick(complete_at(sql, false, 2000, false, 80, true, "\t"), "t1_id"),
            "SELECT t.id,\n  t2.t1_id\nFROM test_schema.t1 AS t\n\t" + joined);
  EXPECT_EQ(pick(complete_at(sql, false, 2000, false, 80, true, "    "), "t1_id"),
            "SELECT t.id,\n  t2.t1_id\nFROM test_schema.t1 AS t\n    " + joined);
  // None: a tab when the line has tabs, else two spaces.
  EXPECT_EQ(pick(complete_at(sql, false), "t1_id"), "SELECT t.id,\n  t2.t1_id\nFROM test_schema.t1 AS t\n  " + joined);
}

TEST(Completion, a_query_in_a_routine_body_keeps_its_indentation) {
  const auto r = complete_at(std::string(k_fk_schema) +
                                 "DELIMITER //\n"
                                 "CREATE PROCEDURE p()\n"
                                 "BEGIN\n"
                                 "\tSELECT 1, test_schema.t1.|;\n"
                                 "END//\n",
                             false);
  EXPECT_EQ(pick(r, "id"),
            "DELIMITER //\nCREATE PROCEDURE p()\nBEGIN\n\tSELECT 1, t.id\n\t\tFROM test_schema.t1 AS t;\nEND//\n");
}

TEST(Completion, an_on_past_the_width_goes_on_the_next_line) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT t.id, test_schema.t2.| FROM test_schema.t1 AS t;", false, 2000, false, 40);
  EXPECT_EQ(pick(r, "t1_id"),
            "SELECT t.id, t2.t1_id FROM test_schema.t1 AS t\n"
            "  LEFT OUTER JOIN test_schema.t2 AS t2\n    ON t2.t1_id = t.id;");
}

TEST(Completion, added_lines_end_as_the_statement_s_do) {
  const auto r = complete_at(
      std::string(k_fk_schema) + "SELECT t.id,\r\n  test_schema.t2.|\r\nFROM test_schema.t1 AS t;", false);
  EXPECT_EQ(pick(r, "t1_id"),
            "SELECT t.id,\r\n  t2.t1_id\r\nFROM test_schema.t1 AS t\r\n"
            "  LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;");
}

TEST(Completion, added_lines_end_as_the_statement_s_do_in_a_document_with_other_endings) {
  // A CRLF line elsewhere, an LF statement at the end with nothing after it.
  const auto r = complete_at(
      "-- crlf\r\n" + std::string(k_fk_schema) + "SELECT t.id,\n  test_schema.t2.|\nFROM test_schema.t1 AS t;",
      false);
  EXPECT_EQ(pick(r, "t1_id"),
            "SELECT t.id,\n  t2.t1_id\nFROM test_schema.t1 AS t\n"
            "  LEFT OUTER JOIN test_schema.t2 AS t2 ON t2.t1_id = t.id;");
}

TEST(Completion, a_function_name_is_escaped_in_its_snippet) {
  const auto r = complete_at(
      "CREATE FUNCTION shop.calc$total(a INT) RETURNS INT RETURN 1;\nUSE shop;\nSELECT calc|;", false, 2000,
      true);
  const auto *it = r.item("calc$total");
  ASSERT_NE(it, nullptr);
  EXPECT_EQ(it->insert_text, "calc\\$total($0)");
  EXPECT_TRUE(it->snippet);
}

TEST(Completion, added_keywords_follow_the_keyword_case) {
  const auto f = complete_at(std::string(k_fk_schema) + "SELECT test_schema.t1.|;", false, 2000, false, 80, false);
  EXPECT_EQ(pick(f, "id"), "SELECT t.id\n  from test_schema.t1 as t;");
  const auto j = complete_at(
      std::string(k_fk_schema) + "SELECT t.id, test_schema.t2.| FROM test_schema.t1 AS t;", false, 2000, false, 80,
      false);
  EXPECT_EQ(pick(j, "t1_id"),
            "SELECT t.id, t2.t1_id FROM test_schema.t1 AS t\n"
            "  left outer join test_schema.t2 as t2 on t2.t1_id = t.id;");
}

TEST(Completion, a_snippet_may_carry_the_from_on_a_line_of_its_own) {
  const auto r = complete_at(std::string(k_fk_schema) + "SELECT 1,\n  test_schema.t1.|;", false, 2000, true);
  const auto *id = r.item("id");
  ASSERT_NE(id, nullptr);
  EXPECT_TRUE(id->snippet);
  EXPECT_EQ(id->insert_text, "id$0\n  FROM test_schema.t1 AS t");
}

}  // namespace mdbls

namespace mdbls {

namespace {

// What completing at the '|' of `sql` wants of a live catalog that knows
// the schemas shop (only its name) and other (listed, with one table), and
// not all schema names.
std::set<Object_key> wanted_at(const std::string &sql, const std::string &current = "shop") {
  Schema shop;
  shop.name = "shop";
  shop.listing.partial = true;
  Schema other;
  other.name = "other";
  other.listing.partial = true;
  other.listing.add("", "");
  other.tables.emplace_back().name = "known";
  Listing schemas;
  schemas.partial = true;
  auto catalog = std::make_shared<const Catalog>(Catalog::from_schemas({shop, other}, schemas));
  std::string text = sql;
  const size_t bar = text.find('|');
  text.erase(bar, 1);
  const auto index = Statement_index::build(text);
  Catalog_view view;
  view.add({catalog, Layer_kind::live, current});
  Parser_cache cache;
  (void)complete(text, index, static_cast<uint32_t>(bar), view, cache);
  return view.wanted();
}

}  // namespace

TEST(Completion_partial_catalog, tables_of_a_schema_not_listed_are_wanted_by_what_is_typed) {
  const auto w = wanted_at("SELECT * FROM ord|");
  EXPECT_TRUE(w.count(listing_key("shop", "table", "ord"))) << w.size();
  EXPECT_TRUE(w.count(listing_key("shop", "view", "ord")));
  // Not the routines, nor other schemas' objects.
  for (const auto &k : w) {
    EXPECT_NE(listed_type(k), "procedure");
    EXPECT_NE(k.schema, "other");
  }
}

TEST(Completion_partial_catalog, a_listed_schema_wants_nothing) {
  const auto w = wanted_at("SELECT * FROM other.|");
  for (const auto &k : w) EXPECT_NE(k.schema, "other") << k.type;
}

TEST(Completion_partial_catalog, a_schema_named_with_a_dot_is_listed) {
  const auto w = wanted_at("SELECT * FROM sales.|");
  EXPECT_TRUE(w.count(listing_key("sales", "table", "")));
}

TEST(Completion_partial_catalog, a_table_in_use_is_read_by_name) {
  const auto w = wanted_at("SELECT | FROM orders");
  EXPECT_TRUE(w.count(Object_key{"shop", "orders", "table"}));
}

TEST(Completion_partial_catalog, nothing_of_a_schema_without_a_current_one) {
  const auto w = wanted_at("SELECT * FROM ord|", "");
  for (const auto &k : w) EXPECT_EQ(listed_type(k), "schema") << k.schema << " " << k.type;
}

}  // namespace mdbls
