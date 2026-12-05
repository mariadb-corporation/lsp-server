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

// Name resolution, hover, references and signature help.

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "mdbls/completion.h"
#include "mdbls/navigation.h"
#include "mdbls/outline.h"

namespace mdbls {

namespace {

const char *const k_schema = R"(CREATE DATABASE sakila;
USE sakila;
CREATE TABLE actor (actor_id INT NOT NULL, first_name VARCHAR(45) COMMENT 'given name',
  PRIMARY KEY (actor_id));
CREATE TABLE film (film_id INT NOT NULL, title VARCHAR(100), actor_id INT,
  FOREIGN KEY (actor_id) REFERENCES actor (actor_id));
CREATE PROCEDURE refresh_all(IN since DATE, OUT n INT) SELECT 1;
CREATE FUNCTION film_count(a INT) RETURNS INT RETURN 1;
)";

Parser_pool &pool() {
  static Parser_pool p(2);
  return p;
}

struct Doc {
  std::string text;
  uint32_t cursor = 0;
  Statement_index index;
  std::shared_ptr<Outline> outline;
  Catalog_view view;
  Parser_cache cache;

  explicit Doc(const std::string &sql, bool with_schema = true) {
    text = (with_schema ? std::string(k_schema) : std::string()) + sql;
    const size_t bar = text.find('|');
    if (bar != std::string::npos) {
      text.erase(bar, 1);
      cursor = static_cast<uint32_t>(bar);
    }
    index = Statement_index::build(text);
    outline = std::make_shared<Outline>(build_outline(text, index, pool()));
    view.add({std::shared_ptr<const Catalog>(outline, &outline->catalog), Layer_kind::document, {}});
    const auto at = statement_at(index, cursor);
    view.set_current_schema(schema_in_use(text, index, at ? *at : index.find(cursor)));
  }

  size_t statement() const { return *statement_at(index, cursor); }

  Resolution resolve() {
    const Statement &st = index.statements()[statement()];
    names = std::make_unique<Statement_names>(cache.get("", k_default_version_id, true),
                                              index.text_of(text, st), st.begin);
    return Name_resolver(view, *names).resolve_at(cursor);
  }

  std::string hover() { return hover_markdown(resolve()); }

  // The texts of the references to what the cursor names.
  std::vector<std::string> references() {
    const auto r = resolve();
    std::vector<std::string> out;
    for (const auto &ref : find_references(text, index, r.id, statement(), view, pool())) {
      out.push_back(text.substr(ref.range.begin, ref.range.end - ref.range.begin) +
                    (ref.defining ? "*" : ""));
    }
    return out;
  }

  std::unique_ptr<Statement_names> names;
};

}  // namespace

TEST(Navigation, hover_table) {
  Doc d("SELECT * FROM fi|lm;");
  const auto r = d.resolve();
  EXPECT_EQ(r.id.kind, Target_kind::table);
  EXPECT_EQ(r.id.schema, "sakila");
  const auto h = hover_markdown(r);
  EXPECT_NE(h.find("**table** `sakila`.`film`"), std::string::npos) << h;
  EXPECT_NE(h.find("title VARCHAR(100)"), std::string::npos) << h;
  EXPECT_NE(h.find("FOREIGN KEY (actor_id) REFERENCES actor (actor_id)"), std::string::npos) << h;
  EXPECT_NE(h.find("Defined in this document."), std::string::npos);
}

TEST(Navigation, hover_column_through_alias) {
  Doc d("SELECT a.first_n|ame FROM actor a;");
  const auto r = d.resolve();
  EXPECT_EQ(r.id.kind, Target_kind::column);
  EXPECT_EQ(r.id.table, "actor");
  ASSERT_NE(r.column, nullptr);
  const auto h = hover_markdown(r);
  EXPECT_NE(h.find("first_name VARCHAR(45)"), std::string::npos) << h;
  EXPECT_NE(h.find("given name"), std::string::npos) << h;
}

// The outline keeps CHARACTER SET and COLLATE out of the type; hover puts
// them back, with ON UPDATE and INVISIBLE.
TEST(Navigation, hover_column_charset_and_attributes) {
  Doc d("CREATE TABLE t (c VARCHAR(10) CHARACTER SET latin1 COLLATE latin1_bin NOT NULL,\n"
        "  ts TIMESTAMP ON UPDATE CURRENT_TIMESTAMP INVISIBLE);\n"
        "SELECT c|, ts FROM t;",
        false);
  const auto h = d.hover();
  EXPECT_NE(h.find("c VARCHAR(10) CHARACTER SET latin1 COLLATE latin1_bin NOT NULL"),
            std::string::npos)
      << h;
  Doc d2("CREATE TABLE t (ts TIMESTAMP ON UPDATE CURRENT_TIMESTAMP INVISIBLE);\nSELECT t|s FROM t;",
         false);
  const auto h2 = d2.hover();
  EXPECT_NE(h2.find("ts TIMESTAMP ON UPDATE CURRENT_TIMESTAMP INVISIBLE"), std::string::npos) << h2;
  Doc d3("CREATE TABLE t (rs TIMESTAMP(6) AS ROW START INVISIBLE, re TIMESTAMP(6) AS ROW END,\n"
         "  PERIOD FOR SYSTEM_TIME (rs, re)) WITH SYSTEM VERSIONING;\nSELECT r|s FROM t;",
         false);
  const auto h3 = d3.hover();
  EXPECT_NE(h3.find("rs TIMESTAMP(6) AS ROW START INVISIBLE"), std::string::npos) << h3;
}

TEST(Navigation, unqualified_column_found_in_the_right_table) {
  Doc d("SELECT tit|le FROM actor JOIN film USING (actor_id);");
  const auto r = d.resolve();
  EXPECT_EQ(r.id.table, "film");
}

TEST(Navigation, hover_alias) {
  Doc d("SELECT a|.actor_id FROM actor a;");
  const auto r = d.resolve();
  EXPECT_EQ(r.id.kind, Target_kind::table_alias);
  ASSERT_TRUE(r.local_definition.has_value());
  EXPECT_EQ(d.text.substr(r.local_definition->begin, 1), "a");
  EXPECT_NE(hover_markdown(r).find("**alias** `a` for table `actor`"), std::string::npos);
}

TEST(Navigation, hover_builtin_functions) {
  Doc d("SELECT CONC|AT('a', 'b');");
  EXPECT_NE(d.hover().find("CONCAT(str1,str2,...)"), std::string::npos);
  Doc k("SELECT COU|NT(*) FROM film;");
  EXPECT_NE(k.hover().find("**function** `COUNT`"), std::string::npos);
}

TEST(Navigation, hover_routines) {
  Doc d("CALL refresh_a|ll(NOW(), @n);");
  const auto h = d.hover();
  EXPECT_NE(h.find("PROCEDURE refresh_all(IN since DATE, OUT n INT)"), std::string::npos) << h;
  Doc f("SELECT film_co|unt(1);");
  EXPECT_NE(f.hover().find("RETURNS INT"), std::string::npos);
}

TEST(Navigation, definitions_resolve_to_themselves) {
  Doc d("SELECT 1;");
  const size_t name = d.text.find("TABLE film") + 6;
  Doc c(d.text.substr(0, name + 1) + "|" + d.text.substr(name + 1), false);
  const auto r = c.resolve();
  EXPECT_EQ(r.id.kind, Target_kind::table);
  EXPECT_TRUE(r.ref.defining);
  ASSERT_NE(r.table, nullptr);
  EXPECT_EQ(r.table->origin.name.begin, name);
}

TEST(Navigation, references_to_a_table) {
  Doc d(
      "SELECT * FROM fi|lm;\n"
      "INSERT INTO film (title) VALUES ('x');\n"
      "SELECT film.title FROM sakila.film;\n"
      "SELECT 'film' FROM actor;\n"
      "CREATE DATABASE other;\n"
      "USE other;\n"
      "SELECT * FROM film;\n");
  // Not the string, and not other.film after USE other.
  EXPECT_EQ(d.references(), (std::vector<std::string>{"film*", "film", "film", "film", "film"}));
}

TEST(Navigation, references_to_a_column) {
  Doc d(
      "SELECT ti|tle FROM film;\n"
      "SELECT f.title FROM film f WHERE f.title > '';\n"
      "UPDATE film SET title = NULL;\n"
      "SELECT first_name AS title FROM actor ORDER BY title;\n");
  // The definition, then each use; the select alias and its use in ORDER BY
  // name something else.
  EXPECT_EQ(d.references(),
            (std::vector<std::string>{"title*", "title", "title", "title", "title"}));
}

// A key or constraint named like a column in ALTER TABLE is not the column.
TEST(Navigation, references_to_a_column_skip_key_names_in_alter_table) {
  Doc d(
      "CREATE TABLE t (k| INT, j INT, KEY k (k), CONSTRAINT k FOREIGN KEY (j) REFERENCES t (k));\n"
      "ALTER TABLE t DROP INDEX k, DROP KEY k, DROP FOREIGN KEY k, DROP CONSTRAINT k;\n"
      "ALTER TABLE t RENAME INDEX k TO k2, ALTER INDEX k IGNORED, DROP COLUMN k;\n"
      "DROP INDEX k ON t;\n",
      false);
  EXPECT_EQ(d.references(), (std::vector<std::string>{"k*", "k", "k", "k"}));
}

// A column named in its table's own expressions: CHECKs, generated
// columns, defaults, PARTITION BY, in CREATE TABLE and ALTER TABLE; not a
// column of another table's, nor of a query.
TEST(Navigation, references_to_a_column_in_its_tables_expressions) {
  Doc d(
      "CREATE TABLE t (a| INT CHECK (a > 0), g INT AS (a + 1), d INT DEFAULT (a * 2), CHECK (a < 9))\n"
      "  PARTITION BY HASH (a);\n"
      "ALTER TABLE t ADD CONSTRAINT c CHECK (a <> 5), ADD COLUMN h INT AS (a - 1);\n"
      "CREATE TABLE u (a INT CHECK (a > 0));\n"
      "CREATE TABLE w AS SELECT a FROM u;\n",
      false);
  EXPECT_EQ(d.references(), (std::vector<std::string>{"a*", "a", "a", "a", "a", "a", "a", "a"}));
}

TEST(Navigation, references_to_a_routine_include_its_drop) {
  Doc d(
      "CALL refresh_a|ll(NOW(), @n);\n"
      "DROP PROCEDURE IF EXISTS refresh_all;\n"
      "DROP PROCEDURE sakila.refresh_all;\n");
  // The use, both DROPs, and the definition in the schema script after them.
  EXPECT_EQ(d.references(), (std::vector<std::string>{"refresh_all*", "refresh_all", "refresh_all", "refresh_all"}));
}

// An event renamed to a routine's name is not a reference to the routine.
TEST(Navigation, references_to_a_routine_skip_an_event_rename) {
  Doc d(
      "CALL refresh_a|ll(NOW(), @n);\n"
      "ALTER EVENT e RENAME TO refresh_all;\n");
  EXPECT_EQ(d.references(), (std::vector<std::string>{"refresh_all*", "refresh_all"}));
}

// Every place a schema is named, and not a table alias spelt like it.
TEST(Navigation, references_to_a_schema) {
  Doc d(
      "SELECT * FROM saki|la.film;\n"
      "ALTER DATABASE sakila CHARACTER SET utf8mb4;\n"
      "GRANT SELECT ON sakila.* TO u;\n"
      "REVOKE ALL ON sakila.film FROM u;\n"
      "SELECT sakila.x FROM film AS sakila;\n"
      "CREATE REST SERVICE /svc;\n"
      "CREATE REST SCHEMA /s ON SERVICE /svc FROM sakila;\n"
      "ALTER REST SCHEMA /s ON SERVICE /svc FROM `sakila`;\n"
      "CREATE REST VIEW /f ON SERVICE /svc SCHEMA /s AS sakila.film;\n");
  EXPECT_EQ(d.references(), (std::vector<std::string>{"sakila*", "sakila", "sakila", "sakila", "sakila", "sakila",
                                                      "sakila", "`sakila`", "sakila"}));
}

TEST(Navigation, references_to_an_alias_stay_in_the_statement) {
  Doc d("SELECT a.actor_id FROM actor a| WHERE a.first_name = 'x';\nSELECT a.film_id FROM film a;");
  EXPECT_EQ(d.references(), (std::vector<std::string>{"a", "a*", "a"}));
}

TEST(Navigation, signature_help_for_builtins) {
  Doc d("SELECT CONCAT('a', |");
  const auto h = signature_help(d.text, d.index, d.cursor, d.view, d.cache, k_default_version_id);
  ASSERT_TRUE(h.has_value());
  ASSERT_EQ(h->signatures.size(), 1u);
  EXPECT_EQ(h->signatures[0].label, "CONCAT(str1,str2,...)");
  EXPECT_EQ(h->active_parameter, 1u);
  ASSERT_EQ(h->signatures[0].params.size(), 3u);

  Doc s("SELECT SUBSTRING(title, 2, |) FROM film;");
  const auto hs = signature_help(s.text, s.index, s.cursor, s.view, s.cache, k_default_version_id);
  ASSERT_TRUE(hs.has_value());
  EXPECT_EQ(hs->active_parameter, 2u);
  EXPECT_EQ(hs->signatures[hs->active_signature].label, "SUBSTRING(str,pos,len)");
}

TEST(Navigation, signature_help_for_routines) {
  Doc d("CALL refresh_all(NOW(), |");
  const auto h = signature_help(d.text, d.index, d.cursor, d.view, d.cache, k_default_version_id);
  ASSERT_TRUE(h.has_value());
  EXPECT_EQ(h->signatures[0].label, "refresh_all(IN since DATE, OUT n INT)");
  EXPECT_EQ(h->active_parameter, 1u);
  ASSERT_EQ(h->signatures[0].params.size(), 2u);
  // Inside a nested call, the inner one counts.
  Doc n("SELECT film_count(CONCAT(|");
  const auto hn = signature_help(n.text, n.index, n.cursor, n.view, n.cache, k_default_version_id);
  ASSERT_TRUE(hn.has_value());
  EXPECT_EQ(hn->signatures[0].label, "CONCAT(str1,str2,...)");
  Doc none("SELECT film_id FROM film WHERE film_id IN (|");
  EXPECT_FALSE(signature_help(none.text, none.index, none.cursor, none.view, none.cache,
                              k_default_version_id)
                   .has_value());
}

}  // namespace mdbls

namespace mdbls {

TEST(Catalog_changes, the_schemas_a_script_changes) {
  Parser_cache cache;
  const auto c = catalog_changes(
      "CREATE TABLE t (id INT);\n"
      "ALTER TABLE sales.orders ADD COLUMN x INT;\n"
      "USE crm;\n"
      "DROP VIEW IF EXISTS v;\n"
      "INSERT INTO audit.log VALUES (1);\n"
      "DELIMITER //\n"
      "CREATE PROCEDURE hr.p() BEGIN SELECT 1; END//\n"
      "DELIMITER ;\n",
      Index_options{}, "shop", cache);
  EXPECT_EQ(c.schemas, (std::vector<std::string>{"shop", "sales", "crm", "hr"}));
  EXPECT_FALSE(c.schema_list);
}

TEST(Catalog_changes, creating_or_dropping_a_schema_changes_the_list) {
  Parser_cache cache;
  auto c = catalog_changes("CREATE OR REPLACE DATABASE x;", Index_options{}, "", cache);
  EXPECT_TRUE(c.schema_list);
  EXPECT_EQ(c.schemas, std::vector<std::string>{"x"});
  c = catalog_changes("drop schema if exists y", Index_options{}, "", cache);
  EXPECT_TRUE(c.schema_list);
  c = catalog_changes("ALTER DATABASE z COMMENT 'c'", Index_options{}, "", cache);
  EXPECT_FALSE(c.schema_list);
  // Past comments, as a dump writes them.
  c = catalog_changes("/* a dump */ -- of x\nCREATE DATABASE /*!32312 IF NOT EXISTS*/ x;", Index_options{}, "", cache);
  EXPECT_TRUE(c.schema_list);
}

TEST(Catalog_changes, no_ddl_no_changes) {
  Parser_cache cache;
  const auto c = catalog_changes("SELECT 1; INSERT INTO t VALUES (1); USE x; SET @a = 1;", Index_options{},
                                 "shop", cache);
  EXPECT_TRUE(c.schemas.empty());
  EXPECT_FALSE(c.schema_list);
  EXPECT_FALSE(c.unknown);
}

TEST(Catalog_changes, statements_that_run_others_may_change_anything) {
  Parser_cache cache;
  for (const char *sql : {"CALL migrate();", "/* go */ EXECUTE IMMEDIATE 'CREATE TABLE store.t2 (id INT)';",
                          "PREPARE s FROM 'DROP TABLE t';", "SOURCE schema.sql;", "\\. schema.sql",
                          "BEGIN NOT ATOMIC CREATE TABLE t (id INT); END;",
                          "IF @a THEN DROP TABLE t; END IF;",
                          "SET STATEMENT max_statement_time=60 FOR ALTER TABLE t ADD c INT;"}) {
    EXPECT_TRUE(catalog_changes(sql, Index_options{}, "shop", cache).unknown) << sql;
  }
  // A transaction is no block, and a routine created is not run.
  for (const char *sql : {"BEGIN; INSERT INTO t VALUES (1); COMMIT;", "BEGIN WORK; COMMIT;", "START TRANSACTION;",
                          "CREATE PROCEDURE p() CALL q();", "SELECT 1; CREATE TABLE t (id INT);"}) {
    EXPECT_FALSE(catalog_changes(sql, Index_options{}, "shop", cache).unknown) << sql;
  }
}

}  // namespace mdbls
