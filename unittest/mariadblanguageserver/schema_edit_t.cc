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

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <algorithm>
#include <map>
#include <random>
#include <string>
#include <variant>

#include "mdbls/completion.h"
#include "mdbls/migration_fold.h"
#include "mdbls/schema_edit.h"
#include "mdbls/source_include.h"

namespace mdbls {
namespace {

Parser_pool &pool() {
  static Parser_pool p(2);
  return p;
}

const std::string k_dir = "/p";

// The files of a project, by name in k_dir.
using Files = std::map<std::string, std::string>;

Source_reader reader(const Files &files) {
  return [files](const std::string &path, std::string *text) {
    for (const auto &[name, t] : files) {
      if (k_dir + "/" + name == path) {
        *text = t;
        return true;
      }
    }
    return false;
  };
}

std::variant<Edit_result, Edit_error> edit(const std::string &script, const Files &files,
                                           const std::string &request) {
  auto parsed = parse_edit_request(request);
  if (auto *e = std::get_if<Edit_error>(&parsed)) return *e;
  Edit_options o;
  o.source_dir = k_dir;
  o.read = reader(files);
  return apply_schema_edits(script, std::get<Edit_request>(parsed), pool(), o);
}

// The request of one schema and these edits (JSON objects).
std::string request(const std::string &schema, const std::string &edits) {
  return "{\"format\": 1, \"schema\": " + (schema.empty() ? std::string("null") : "\"" + schema + "\"") +
         ", \"edits\": [" + edits + "]}";
}

std::string rename_table(const std::string &from, const std::string &to) {
  return R"({"op": "rename_table", "table": ")" + from + R"(", "new_name": ")" + to + "\"}";
}

// The result, after checking that every file's edits give its text.
Edit_result ok(const std::variant<Edit_result, Edit_error> &r) {
  Edit_result none;
  if (const auto *e = std::get_if<Edit_error>(&r)) {
    ADD_FAILURE() << e->kind << ": " << e->message;
    return none;
  }
  const auto &result = std::get<Edit_result>(r);
  for (const auto &f : result.files) {
    EXPECT_EQ(f.text, apply_edits(f.original, f.edits)) << f.path;
  }
  return result;
}

Edit_error failed(const std::variant<Edit_result, Edit_error> &r) {
  Edit_error none;
  if (!std::holds_alternative<Edit_error>(r)) {
    ADD_FAILURE() << "the edit was not refused";
    return none;
  }
  return std::get<Edit_error>(r);
}

// A file of the result: "" is the script.
const Edited_file *file(const Edit_result &r, const std::string &name) {
  for (const auto &f : r.files) {
    if (name.empty() ? f.path.empty() : f.path == k_dir + "/" + name) return &f;
  }
  return nullptr;
}

std::string text(const Edit_result &r, const std::string &name) {
  const auto *f = file(r, name);
  return f ? f->text : "<no file " + name + ">";
}

size_t edit_count(const Edit_result &r, const std::string &name) {
  const auto *f = file(r, name);
  return f ? f->edits.size() : 0;
}

const Table *table(const Edit_result &r, const std::string &schema, const std::string &name) {
  const Schema *s = r.outline.catalog.find(schema);
  return s == nullptr ? nullptr : s->table(name);
}

std::vector<std::string> migration(const Edit_result &r) {
  std::vector<std::string> out;
  for (const auto &m : r.migration) out.push_back(m.sql);
  return out;
}

std::vector<std::string> note_kinds(const Edit_result &r) {
  std::vector<std::string> out;
  for (const auto &n : r.notes) out.push_back(n.kind);
  return out;
}

// A migration statement's or clause's tag: "action object name [(table)] [-> new]".
std::string tag(const Migration_clause &m) {
  std::string t = std::string(to_string(m.action)) + " " + to_string(m.object) + " " + m.name;
  if (!m.table.empty()) t += " (" + m.table + ")";
  if (!m.new_name.empty()) t += " -> " + m.new_name;
  return t;
}
using Tags = std::vector<std::string>;
Tags tags(const Edit_result &r) {
  Tags out;
  for (const auto &m : r.migration) out.push_back(tag(m));
  return out;
}
Tags clause_tags(const Migration_statement &m) {
  Tags out;
  for (const auto &c : m.clauses) out.push_back(tag(c));
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// The edit log

TEST(Edit_log, keeps_edits_in_the_original_text) {
  std::mt19937 rng(7);
  for (int round = 0; round < 500; ++round) {
    std::string original;
    const int length = static_cast<int>(rng() % 40);
    for (int k = 0; k < length; ++k) original += static_cast<char>('a' + rng() % 26);
    Edit_log log(original);
    for (int batch = 0; batch < 6; ++batch) {
      const auto size = static_cast<uint32_t>(log.text().size());
      // Up to three sorted edits that do not overlap.
      std::vector<uint32_t> cuts;
      for (int k = 0; k < 6; ++k) cuts.push_back(size == 0 ? 0 : rng() % (size + 1));
      std::sort(cuts.begin(), cuts.end());
      std::vector<Text_edit> edits;
      for (size_t k = 0; k + 1 < cuts.size(); k += 2) {
        if (rng() % 3 == 0) continue;
        std::string t;
        for (uint32_t n = rng() % 4; n > 0; --n) t += static_cast<char>('A' + rng() % 26);
        edits.push_back({cuts[k], cuts[k + 1], t});
      }
      for (size_t k = 1; k < edits.size(); ++k) {
        if (edits[k].begin < edits[k - 1].end) edits[k].begin = edits[k].end = edits[k - 1].end;
      }
      const std::string expected = apply_edits(log.text(), edits);
      log.apply(edits);
      ASSERT_EQ(expected, log.text());
      ASSERT_EQ(log.text(), apply_edits(original, log.edits()));
      for (size_t k = 1; k < log.edits().size(); ++k) {
        ASSERT_LE(log.edits()[k - 1].end, log.edits()[k].begin);
      }
    }
  }
}

TEST(Edit_log, maps_offsets) {
  Edit_log log("0123456789");
  log.apply({{2, 4, "ab"}, {6, 6, "XYZ"}, {8, 10, ""}});
  EXPECT_EQ("01ab45XYZ67", log.text());
  EXPECT_EQ(0u, log.to_current(0, false).value());
  EXPECT_EQ(2u, log.to_current(2, false).value());
  EXPECT_FALSE(log.to_current(3, false).has_value());  // replaced
  EXPECT_EQ(4u, log.to_current(4, false).value());
  EXPECT_EQ(6u, log.to_current(6, false).value());  // before the insert
  EXPECT_EQ(9u, log.to_current(6, true).value());   // after it
  EXPECT_EQ(11u, log.to_current(10, false).value());
  EXPECT_EQ(2u, log.to_original(3));  // in written text: its start
  EXPECT_EQ(6u, log.to_original(7));
  EXPECT_EQ(7u, log.to_original(10));
}

// ---------------------------------------------------------------------------
// Slice bounds

TEST(Slice_bound, round_trips) {
  const std::vector<std::string> texts = {"a\nbb\nccc\n", "a\r\nbb\r\nccc", "\xc3\xa4x\r\ny\n\n",
                                          "one line"};
  const std::vector<std::string> forms = {"", "1", "-1", "ln1", "ln-1"};
  for (const auto &t : texts) {
    for (uint32_t off = 0; off <= t.size(); ++off) {
      for (const auto &form : forms) {
        for (const bool is_end : {false, true}) {
          const auto b = slice_bound_for(t, form, is_end, off);
          if (!b) continue;
          const auto s = is_end ? slice_source(t, "", *b) : slice_source(t, *b, "");
          ASSERT_TRUE(s.error.empty()) << *b;
          EXPECT_EQ(off, is_end ? s.range.end : s.range.begin)
              << "form " << form << " -> " << *b << (is_end ? " (end)" : " (start)") << " in "
              << testing::PrintToString(t);
        }
      }
    }
  }
  // "\r\n" counts as one character; a line bound only at a line start.
  EXPECT_EQ("3", slice_bound_for("a\r\nb", "9", false, 4).value());
  EXPECT_EQ("ln2", slice_bound_for("a\nb\nc", "ln7", false, 2).value());
  EXPECT_FALSE(slice_bound_for("a\nb\nc", "ln7", false, 3).has_value());
  EXPECT_EQ("ln-2", slice_bound_for("a\nb\nc\n", "ln-1", true, 4).value());
  EXPECT_EQ("", slice_bound_for("abc", "-1", true, 3).value());
}

TEST(Slice_bound, unmap_inverts_map) {
  const std::string a = "-- head\nCREATE TABLE t (id INT);\n";
  const std::string script = "USE s;\nSOURCE 'a.sql'[ln2:];\nSELECT 1;\nSOURCE 'a.sql';\n";
  const auto e = expand_sources(script, k_dir, reader({{"a.sql", a}}));
  ASSERT_EQ(2u, e.includes.size());
  const auto size = static_cast<uint32_t>(e.text.size());
  for (uint32_t off = 0; off < size; ++off) {
    const auto at = e.map(off);
    const auto back = unmap_source(e.segments, size, at.source, at.offset);
    ASSERT_TRUE(back.has_value()) << off;
    EXPECT_EQ(off, *back);
  }
  // The header lies outside the first slice, not the second's; past the end
  // of a text nothing.
  EXPECT_EQ(e.text.find("-- head"), unmap_source(e.segments, size, 2, 0).value());
  EXPECT_FALSE(unmap_source(e.segments, size, 1, 0).has_value());
  EXPECT_FALSE(unmap_source(e.segments, size, 1, static_cast<uint32_t>(a.size())).has_value());
}

// ---------------------------------------------------------------------------
// Requests

TEST(Schema_edit, request_errors) {
  auto kind = [](const std::string &json) {
    const auto r = parse_edit_request(json);
    return std::holds_alternative<Edit_error>(r) ? std::get<Edit_error>(r).kind : "ok";
  };
  EXPECT_EQ("bad-request", kind("[]"));
  EXPECT_EQ("bad-request", kind(R"({"format": 2, "edits": []})"));
  EXPECT_EQ("bad-request", kind(R"({"format": 1})"));
  // An op this binary does not know: perhaps a newer one does.
  EXPECT_EQ("unsupported", kind(request("s", R"({"op": "rename"})")));
  EXPECT_NE(std::string::npos,
            std::get<Edit_error>(parse_edit_request(request("s", R"({"op": "add_widget"})"))).message.find("newer"));
  EXPECT_EQ("bad-request", kind(request("s", R"({"op": "rename_table", "table": "t"})")));
  EXPECT_EQ("bad-request", kind(request("s", R"({"op": "rename_table", "table": "t", "new_name": ""})")));
  EXPECT_EQ("bad-request", kind(request("s", rename_table("t", std::string(65, 'x')))));
  EXPECT_EQ("bad-request", kind(request("s", rename_table("t", "x "))));
  EXPECT_EQ("bad-request",
            kind(request("s", R"({"op": "rename_routine", "routine": "r", "kind": "x", "new_name": "q"})")));
  EXPECT_EQ("ok", kind(request("", rename_table("t", std::string(64, 'x')))));
  EXPECT_EQ("ok", kind(request("s", R"({"op": "drop_table", "table": "t"})")));
  // The ops of PR 2 on: unknown members, missing or empty structs.
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "drop_table", "table": "t", "cascade": true})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "add_table", "table": {"name": "t", "columns": []}})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "add_table", "table": {"name": "t"}})j")));
  EXPECT_EQ("bad-request",
            kind(request("s", R"j({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT", "nullabel": false}})j")));
  EXPECT_EQ("bad-request",
            kind(request("s", R"j({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT"}, "after": "a", "first": true})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "add_column", "table": "t", "column": {"name": "c"}})j")));
  EXPECT_EQ("bad-request",
            kind(request("s", R"j({"op": "add_table", "table": {"name": "t", "columns": [{"name": "a", "type": "INT"}], "indexes": [{"kind": "key", "columns": ["a"]}]}})j")));
  EXPECT_EQ("bad-request",
            kind(request("s", R"j({"op": "add_table", "table": {"name": "t", "columns": [{"name": "a", "type": "INT"}], "foreign_keys": [{"columns": ["a"], "references": {"table": "u", "columns": ["x", "y"]}}]}})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "add_view", "view": {"name": "v", "definition": " "}})j")));
  EXPECT_EQ("bad-request",
            kind(request("s", R"j({"op": "add_routine", "routine": {"name": "f", "kind": "function", "body": "RETURN 1"}})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "set_table_options", "table": "t", "options": {}})j")));
  EXPECT_EQ("bad-request", kind(request("s", R"j({"op": "set_table_options", "table": "t", "options": {"engine": 1}})j")));
  // Outline objects come back with their positions, which are ignored.
  EXPECT_EQ("ok",
            kind(request("s", R"j({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT", "range": {}, "selection_range": {}}})j")));
  // A view's `reads` too: the definition says what it reads.
  EXPECT_EQ("ok",
            kind(request("s", R"j({"op": "add_view", "view": {"name": "v2", "definition": "SELECT 1", "reads": [{"kind": "table_or_view", "schema": null, "name": "t"}]}})j")));
  // And column types (column_types): the type says what they are.
  EXPECT_EQ("ok",
            kind(request("s", R"j({"op": "add_column", "table": "t", "column": {"name": "c2", "type": "BOOL", "column_type": "tinyint(1)"}})j")));
  EXPECT_EQ("ok",
            kind(request("s", R"j({"op": "add_routine", "routine": {"name": "f2", "kind": "function", "parameters": [{"mode": null, "name": "a", "type": "INT", "column_type": "int(11)"}], "returns": "INT", "returns_column_type": "int(11)", "body": "RETURN a"}})j")));
}

TEST(Schema_edit, supported_ops) {
  EXPECT_EQ(
      "rename_table rename_column rename_view rename_routine add_table drop_table add_column modify_column "
      "drop_column add_index drop_index add_foreign_key drop_foreign_key set_table_options add_view drop_view "
      "add_routine drop_routine set_primary_key add_trigger drop_trigger rename_trigger add_event drop_event rename_event add_sequence "
      "drop_sequence rename_sequence rename_schema replace_view replace_routine replace_trigger replace_event replace_table",
      supported_edit_ops());
}

// ---------------------------------------------------------------------------
// Renames

TEST(Schema_edit, rename_table_in_one_text) {
  const std::string script =
      "CREATE TABLE customer (id INT PRIMARY KEY, name TEXT);\n"
      "CREATE TABLE orders (id INT, cid INT,\n"
      "  FOREIGN KEY (cid) REFERENCES customer (id));\n"
      "CREATE VIEW v AS SELECT c.name FROM customer c JOIN orders o ON o.cid = c.id;\n"
      "INSERT INTO customer VALUES (1, 'customer');\n";
  const auto r = ok(edit(script, {}, request("", rename_table("customer", "client"))));
  EXPECT_EQ(
      "CREATE TABLE client (id INT PRIMARY KEY, name TEXT);\n"
      "CREATE TABLE orders (id INT, cid INT,\n"
      "  FOREIGN KEY (cid) REFERENCES client (id));\n"
      "CREATE VIEW v AS SELECT c.name FROM client c JOIN orders o ON o.cid = c.id;\n"
      "INSERT INTO client VALUES (1, 'customer');\n",
      text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"RENAME TABLE `customer` TO `client`"}, migration(r));
  // The string literal is data, not dynamic SQL, but nothing tells them apart.
  EXPECT_EQ(std::vector<std::string>{"name-in-string"}, note_kinds(r));
  ASSERT_NE(nullptr, table(r, "", "client"));
  EXPECT_EQ("client", table(r, "", "orders")->foreign_keys[0].ref_table);
}

TEST(Schema_edit, rename_across_sliced_includes) {
  // a.sql is included twice, b.sql with a character slice whose end must
  // move when the renamed name gets shorter.
  const std::string a =
      "-- header\n"
      "CREATE TABLE customer (id INT PRIMARY KEY);\n"
      "CREATE TABLE orders (id INT, cid INT, FOREIGN KEY (cid) REFERENCES customer (id));\n"
      "-- middle\n"
      "CREATE VIEW v AS SELECT id FROM customer;\n";
  const std::string b =
      "-- b header\n"
      "INSERT INTO customer VALUES ('customer');\n"
      "SELECT 'not this';\n";
  const auto b_begin = b.find("INSERT");
  const auto b_end = b.find("SELECT");
  const std::string script = "USE s;\n"
                             "SOURCE 'a.sql'[ln2:ln3];\n"
                             "SOURCE 'b.sql'[" + std::to_string(b_begin) + ":" + std::to_string(b_end) + "];\n"
                             "SOURCE 'a.sql'[ln5:];\n"
                             "SOURCE 'b.sql'[" + std::to_string(b_begin) + ":-19];\n";
  const auto r = ok(edit(script, {{"a.sql", a}, {"b.sql", b}}, request("s", rename_table("customer", "client"))));
  EXPECT_EQ(3u, edit_count(r, "a.sql"));  // once, for both directives
  EXPECT_EQ(1u, edit_count(r, "b.sql"));
  // The positive end moved by the two characters "customer" lost; the
  // negative one and the line bounds stay.
  EXPECT_EQ("USE s;\n"
            "SOURCE 'a.sql'[ln2:ln3];\n"
            "SOURCE 'b.sql'[" + std::to_string(b_begin) + ":" + std::to_string(b_end - 2) + "];\n"
            "SOURCE 'a.sql'[ln5:];\n"
            "SOURCE 'b.sql'[" + std::to_string(b_begin) + ":-19];\n",
            text(r, ""));
  ASSERT_NE(nullptr, table(r, "s", "client"));
  EXPECT_EQ(nullptr, table(r, "s", "customer"));
  EXPECT_TRUE(r.outline.notes.empty());
  // The literal of b.sql, included twice, is noted once.
  EXPECT_EQ(std::vector<std::string>{"name-in-string"}, note_kinds(r));
  EXPECT_EQ(b.find("'customer'"), r.notes[0].at);  // the token starts at its quote
  // The view of the second include is in a.sql, after the rename.
  const auto *v = r.outline.catalog.find("s")->view("v");
  ASSERT_NE(nullptr, v);
  EXPECT_EQ("SELECT id FROM client", v->definition);
  // In the JSON, files by their path relative to the source folder.
  rapidjson::Document d;
  d.Parse(edit_result_json(r, "-", k_dir).c_str());
  ASSERT_TRUE(d.IsObject());
  std::vector<std::string> names;
  for (const auto &f : d["files"].GetArray()) names.push_back(f["file"].GetString());
  EXPECT_EQ((std::vector<std::string>{"-", "a.sql", "b.sql"}), names);
  EXPECT_EQ(1, d["files"][1]["edits"][0]["range"]["start"]["line"].GetInt());
  EXPECT_TRUE(d["outline"].IsObject());
}

TEST(Schema_edit, file_included_twice_with_different_slices) {
  // The edit of the first line lies before the second directive's
  // selection, whose positive start moves with it.
  const std::string a = "CREATE TABLE t (id INT);\nINSERT INTO t VALUES (1);\n";
  const std::string script = "SOURCE 'a.sql'[:25];\nSOURCE 'a.sql'[25:];\n";
  const auto r = ok(edit(script, {{"a.sql", a}}, request("", rename_table("t", "tt"))));
  EXPECT_EQ(2u, edit_count(r, "a.sql"));
  EXPECT_EQ("SOURCE 'a.sql'[:26];\nSOURCE 'a.sql'[26:];\n", text(r, ""));
  EXPECT_EQ("tt", table(r, "", "tt")->name);
}

TEST(Schema_edit, rename_column_defined_by_alter_table) {
  const std::string script =
      "CREATE TABLE t (id INT);\n"
      "ALTER TABLE t ADD COLUMN email VARCHAR(80), ADD INDEX (email);\n"
      "CREATE TABLE u (e VARCHAR(80), FOREIGN KEY (e) REFERENCES t (email));\n"
      "UPDATE t SET email = NULL WHERE email = '';\n";
  const auto r = ok(edit(script, {},
                          request("", R"({"op": "rename_column", "table": "t", "column": "EMAIL", "new_name": "mail"})")));
  EXPECT_EQ(
      "CREATE TABLE t (id INT);\n"
      "ALTER TABLE t ADD COLUMN mail VARCHAR(80), ADD INDEX (mail);\n"
      "CREATE TABLE u (e VARCHAR(80), FOREIGN KEY (e) REFERENCES t (mail));\n"
      "UPDATE t SET mail = NULL WHERE mail = '';\n",
      text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `email` TO `mail`"}, migration(r));
}

TEST(Schema_edit, rename_column_in_its_tables_expressions) {
  // MariaDB renames the column there too (RENAME COLUMN, checked on 12.3).
  const std::string script =
      "CREATE TABLE t (a INT CHECK (a > 0), g INT AS (a + 1), d INT DEFAULT (a * 2), CHECK (a < 9))\n"
      "  PARTITION BY HASH (a);\n"
      "ALTER TABLE t ADD CONSTRAINT c CHECK (`a` <> 5);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_column", "table": "t", "column": "a", "new_name": "b"})j")));
  EXPECT_EQ("CREATE TABLE t (b INT CHECK (b > 0), g INT AS (b + 1), d INT DEFAULT (b * 2), CHECK (b < 9))\n"
            "  PARTITION BY HASH (b);\n"
            "ALTER TABLE t ADD CONSTRAINT c CHECK (`b` <> 5);\n",
            text(r, ""));
  // One the reference search does not resolve (a schema it cannot place)
  // would be left behind: refused.
  const auto f = failed(edit("CREATE TABLE t (a INT, CHECK (test.t.a > 0));\n", {},
                             request("", R"j({"op": "rename_column", "table": "t", "column": "a", "new_name": "b"})j")));
  EXPECT_EQ("self-check: a check of `t` still names `a`", f.kind + ": " + f.message);
  // A keyword or a type spelled like it is no reference to it.
  const auto k = ok(edit("CREATE TABLE t (year INT, d DATE DEFAULT (CURRENT_DATE + INTERVAL 1 YEAR),\n"
                         "  e DATE DEFAULT (CAST('2020-01-01' AS date)));\n",
                         {}, request("", R"j({"op": "rename_column", "table": "t", "column": "year", "new_name": "date"})j")));
  EXPECT_EQ("CREATE TABLE t (date INT, d DATE DEFAULT (CURRENT_DATE + INTERVAL 1 YEAR),\n"
            "  e DATE DEFAULT (CAST('2020-01-01' AS date)));\n",
            text(k, ""));
  // Another table's column or a query's alias of the table's name is not
  // the table's: no refusal.
  const auto o = ok(edit("CREATE TABLE t (year INT, d DATE DEFAULT (CURRENT_DATE + INTERVAL 1 YEAR));\n"
                         "CREATE TABLE u (year INT);\nCREATE VIEW v AS SELECT t.year FROM u AS t;\n",
                         {}, request("", R"j({"op": "rename_column", "table": "t", "column": "year", "new_name": "yr"})j")));
  EXPECT_EQ("CREATE TABLE t (yr INT, d DATE DEFAULT (CURRENT_DATE + INTERVAL 1 YEAR));\n"
            "CREATE TABLE u (year INT);\nCREATE VIEW v AS SELECT t.year FROM u AS t;\n",
            text(o, ""));
}

TEST(Schema_edit, quoting_follows_each_token) {
  const std::string script =
      "CREATE TABLE `a` (id INT);\n"
      "INSERT INTO a VALUES (1);\n"
      "SELECT * FROM `a`;\n";
  const auto r = ok(edit(script, {}, request("", rename_table("a", "select"))));
  EXPECT_EQ(
      "CREATE TABLE `select` (id INT);\n"
      "INSERT INTO `select` VALUES (1);\n"
      "SELECT * FROM `select`;\n",
      text(r, ""));
  const auto r2 = ok(edit(script, {}, request("", rename_table("a", "b`c"))));
  EXPECT_EQ("CREATE TABLE `b``c` (id INT);\nINSERT INTO `b``c` VALUES (1);\nSELECT * FROM `b``c`;\n",
            text(r2, ""));
  const auto r3 = ok(edit(script, {}, request("", rename_table("a", "plain"))));
  EXPECT_EQ("CREATE TABLE `plain` (id INT);\nINSERT INTO plain VALUES (1);\nSELECT * FROM `plain`;\n",
            text(r3, ""));
}

TEST(Schema_edit, case_change_is_a_rename) {
  const auto r = ok(edit("CREATE TABLE t (a INT);\nSELECT a FROM t;\n", {}, request("", rename_table("t", "T"))));
  EXPECT_EQ("CREATE TABLE T (a INT);\nSELECT a FROM T;\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"RENAME TABLE `t` TO `T`"}, migration(r));
}

TEST(Schema_edit, the_same_name_again_changes_nothing) {
  // RENAME TABLE t TO t fails on the server: no edit, no migration.
  const std::string script = "CREATE TABLE t (a INT);\nCREATE PROCEDURE p() SELECT a FROM t;\n";
  const auto r = ok(edit(script, {},
                         request("", rename_table("t", "t") + "," +
                                         R"({"op": "rename_column", "table": "t", "column": "a", "new_name": "a"})" +
                                         "," + R"({"op": "rename_routine", "routine": "p", "new_name": "p"})")));
  EXPECT_EQ(script, text(r, ""));
  EXPECT_EQ(0u, edit_count(r, ""));
  EXPECT_TRUE(r.migration.empty());
  EXPECT_TRUE(r.notes.empty());
}

TEST(Schema_edit, crlf_files) {
  const std::string a = "-- head\r\nCREATE TABLE customer (id INT);\r\nINSERT INTO customer VALUES (1);\r\n-- tail\r\n";
  // A character slice over "\r\n" files: "\r\n" counts as one character.
  const std::string script = "USE s;\r\nSOURCE 'a.sql'[8:-8];\r\n";
  const auto r = ok(edit(script, {{"a.sql", a}}, request("s", rename_table("customer", "c"))));
  EXPECT_EQ("-- head\r\nCREATE TABLE c (id INT);\r\nINSERT INTO c VALUES (1);\r\n-- tail\r\n", text(r, "a.sql"));
  EXPECT_EQ(script, text(r, ""));
  rapidjson::Document d;
  d.Parse(edit_result_json(r, "-", k_dir).c_str());
  const auto &e = d["files"][0]["edits"];
  EXPECT_EQ(2u, e.Size());
  EXPECT_EQ(2, e[1]["range"]["start"]["line"].GetInt());
  EXPECT_EQ(12, e[1]["range"]["start"]["character"].GetInt());
}

TEST(Schema_edit, routines_in_delimiter_blocks) {
  const std::string script =
      "DELIMITER %%\n"
      "CREATE PROCEDURE p()\nBEGIN\n  SELECT 1;\nEND%%\n"
      "CREATE PROCEDURE q()\nBEGIN\n  CALL p();\nEND%%\n"
      "DELIMITER ;\n"
      "CALL p();\n";
  const auto r = ok(edit(script, {}, request("", R"({"op": "rename_routine", "routine": "P", "new_name": "p2"})")));
  EXPECT_EQ(
      "DELIMITER %%\n"
      "CREATE PROCEDURE p2()\nBEGIN\n  SELECT 1;\nEND%%\n"
      "CREATE PROCEDURE q()\nBEGIN\n  CALL p2();\nEND%%\n"
      "DELIMITER ;\n"
      "CALL p2();\n",
      text(r, ""));
  // No delimiter in the migration: it runs inside a stored procedure.
  EXPECT_EQ((std::vector<std::string>{"DROP PROCEDURE `p`", "CREATE PROCEDURE p2()\nBEGIN\n  SELECT 1;\nEND"}),
            migration(r));
  EXPECT_EQ(std::vector<std::string>{"routine-recreated"}, note_kinds(r));
}

TEST(Schema_edit, routine_kinds) {
  const std::string script =
      "DROP PROCEDURE IF EXISTS r;\n"
      "CREATE PROCEDURE r() SELECT r();\n"
      "DROP FUNCTION IF EXISTS r;\n"
      "CREATE FUNCTION r() RETURNS INT RETURN 1;\n"
      "CALL r();\n"
      "SELECT r();\n";
  EXPECT_EQ("bad-request",
            failed(edit(script, {}, request("", R"({"op": "rename_routine", "routine": "r", "new_name": "x"})"))).kind);
  // A procedure and a function of one name: each renamed on its own.
  EXPECT_EQ("DROP PROCEDURE IF EXISTS r;\n"
            "CREATE PROCEDURE r() SELECT f();\n"
            "DROP FUNCTION IF EXISTS f;\n"
            "CREATE FUNCTION f() RETURNS INT RETURN 1;\n"
            "CALL r();\n"
            "SELECT f();\n",
            text(ok(edit(script, {}, request("", R"({"op": "rename_routine", "routine": "r", "kind": "function", "new_name": "f"})"))), ""));
  EXPECT_EQ("DROP PROCEDURE IF EXISTS p;\n"
            "CREATE PROCEDURE p() SELECT r();\n"
            "DROP FUNCTION IF EXISTS r;\n"
            "CREATE FUNCTION r() RETURNS INT RETURN 1;\n"
            "CALL p();\n"
            "SELECT r();\n",
            text(ok(edit(script, {}, request("", R"({"op": "rename_routine", "routine": "r", "kind": "procedure", "new_name": "p"})"))), ""));
  const auto r = ok(edit("CREATE FUNCTION r() RETURNS INT RETURN 1;\nSELECT r();\n", {},
                         request("", R"({"op": "rename_routine", "routine": "r", "kind": "function", "new_name": "f"})")));
  EXPECT_EQ("CREATE FUNCTION f() RETURNS INT RETURN 1;\nSELECT f();\n", text(r, ""));
  EXPECT_EQ("DROP FUNCTION `r`", migration(r)[0]);
  EXPECT_EQ("unknown-object",
            failed(edit("CREATE FUNCTION r() RETURNS INT RETURN 1;\n", {},
                        request("", R"({"op": "rename_routine", "routine": "r", "kind": "procedure", "new_name": "f"})")))
                .kind);
}

TEST(Schema_edit, rename_view) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE VIEW v AS SELECT a FROM t;\n"
      "CREATE VIEW w AS SELECT a FROM v;\n";
  const auto r = ok(edit(script, {}, request("", R"({"op": "rename_view", "view": "v", "new_name": "v1"})")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nCREATE VIEW v1 AS SELECT a FROM t;\nCREATE VIEW w AS SELECT a FROM v1;\n",
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"RENAME TABLE `v` TO `v1`"}, migration(r));
  // Tables and views share a namespace.
  EXPECT_EQ("name-taken",
            failed(edit(script, {}, request("", R"({"op": "rename_view", "view": "v", "new_name": "T"})"))).kind);
  EXPECT_EQ("unknown-object",
            failed(edit(script, {}, request("", R"({"op": "rename_view", "view": "t", "new_name": "x"})"))).kind);
}

TEST(Schema_edit, edits_apply_in_order) {
  const std::string script = "USE s;\nCREATE TABLE a (x INT);\nCREATE TABLE b (y INT, FOREIGN KEY (y) REFERENCES a (x));\n";
  const auto r = ok(edit(script, {},
                          request("s", rename_table("a", "c") + "," +
                                           R"({"op": "rename_column", "table": "c", "column": "x", "new_name": "z"})" +
                                           "," + rename_table("b", "a"))));
  EXPECT_EQ("USE s;\nCREATE TABLE c (z INT);\nCREATE TABLE a (y INT, FOREIGN KEY (y) REFERENCES c (z));\n", text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"RENAME TABLE `a` TO `c`", "ALTER TABLE `c` RENAME COLUMN `x` TO `z`",
                                      "RENAME TABLE `b` TO `a`"}),
            migration(r));
  EXPECT_EQ(0u, r.migration[0].edit);
  EXPECT_EQ(2u, r.migration[2].edit);
}

TEST(Schema_edit, all_or_nothing) {
  const std::string script = "CREATE TABLE a (x INT);\nCREATE TABLE b (y INT);\n";
  const auto e = failed(edit(script, {},
                              request("", rename_table("a", "c") + "," + rename_table("a", "d") + "," +
                                              rename_table("b", "e"))));
  EXPECT_EQ("unknown-object", e.kind);
  EXPECT_EQ(1u, e.edit.value());
  EXPECT_EQ("name-taken", failed(edit(script, {}, request("", rename_table("a", "B")))).kind);
}

TEST(Schema_edit, names_in_the_request_schema_and_before_use) {
  const std::string script =
      "CREATE TABLE early (a INT);\n"
      "USE s;\n"
      "CREATE TABLE t (a INT);\n"
      "USE other;\n"
      "CREATE TABLE o (a INT);\n";
  EXPECT_EQ("x", table(ok(edit(script, {}, request("s", rename_table("early", "x")))), "", "x")->name);
  EXPECT_EQ("x", table(ok(edit(script, {}, request("s", rename_table("t", "x")))), "s", "x")->name);
  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("s", rename_table("o", "x")))).kind);
}

std::string rename_schema(const std::string &from, const std::string &to, bool comments = false) {
  return R"({"op": "rename_schema", "schema": ")" + from + R"(", "new_name": ")" + to + "\"" +
         (comments ? R"(, "comments": true)" : "") + "}";
}

// `with` for every `marker` in `text`.
std::string fill(std::string text, const std::string &marker, const std::string &with) {
  for (size_t p = 0; (p = text.find(marker, p)) != std::string::npos; p += with.size()) {
    text.replace(p, marker.size(), with);
  }
  return text;
}

TEST(Schema_edit, rename_schema) {
  // {S}: a name the rename takes; {C}: one in a comment, with "comments".
  // Not the alias spelt like the schema, the string, nor `x`.`shop`.
  const std::string script =
      "-- `{C}`\n"
      "DROP SCHEMA IF EXISTS {S};\n"
      "CREATE SCHEMA IF NOT EXISTS {S};\n"
      "ALTER DATABASE {S} CHARACTER SET utf8mb4;\n"
      "USE {S};\n"
      "-- TABLE `{C}`.`t`\n"
      "DROP TABLE IF EXISTS {S}.t;\n"
      "CREATE TABLE {S}.t (id INT PRIMARY KEY, x INT);\n"
      "CREATE TABLE `{S}`.u (id INT PRIMARY KEY, t_id INT, FOREIGN KEY (t_id) REFERENCES {S}.t (id));\n"
      "CREATE INDEX ix ON {S}.u (t_id);\n"
      "RENAME TABLE {S}.u TO {S}.u2;\n"
      "CREATE SEQUENCE {S}.sq;\n"
      "CREATE VIEW {S}.v AS SELECT {S}.t.id, NEXTVAL({S}.sq) FROM {S}.t;\n"
      "-- Create the `{C}`.`msm_schema_version` VIEW; not `x`.`shop`\n"
      "SELECT shop.x FROM t AS shop;\n"
      "DELIMITER $$\n"
      "CREATE PROCEDURE {S}.p() BEGIN\n"
      "  INSERT INTO {S}.t (id) SELECT id FROM {S}.u2; -- `{C}` in a body\n"
      "  SET @q = 'SELECT * FROM shop.t';\n"
      "END$$\n"
      "DELIMITER ;\n"
      "CREATE FUNCTION {S}.f() RETURNS INT RETURN (SELECT COUNT(*) FROM {S}.t);\n"
      "CREATE TRIGGER {S}.tr BEFORE INSERT ON {S}.t FOR EACH ROW SET NEW.x = {S}.f();\n"
      "CREATE EVENT {S}.ev ON SCHEDULE EVERY 1 DAY DO DELETE FROM {S}.t;\n"
      "CALL {S}.p();\n"
      "GRANT SELECT ON {S}.* TO u;\n"
      "REVOKE ALL ON {S}.t FROM u;\n"
      "/*!50001 CREATE VIEW {S}.v2 AS SELECT 1 */;\n";
  auto with = [&](const std::string &s, const std::string &c) { return fill(fill(script, "{S}", s), "{C}", c); };
  const std::string original = with("shop", "shop");
  const auto r = ok(edit(original, {}, request("shop", rename_schema("shop", "store"))));
  EXPECT_EQ(with("store", "shop"), text(r, ""));
  EXPECT_TRUE(r.migration.empty());
  EXPECT_EQ(std::vector<std::string>{"name-in-string"}, note_kinds(r));
  EXPECT_NE(nullptr, r.outline.catalog.find("store"));
  EXPECT_EQ(nullptr, r.outline.catalog.find("shop"));
  const auto c = ok(edit(original, {}, request("shop", rename_schema("shop", "store", true))));
  EXPECT_EQ(with("store", "store"), text(c, ""));
}

TEST(Schema_edit, rename_schema_quoting_and_errors) {
  const std::string script = "CREATE SCHEMA `shop`;\nUSE shop;\nCREATE TABLE \"shop\".t (a INT);\nCREATE SCHEMA other;\n";
  auto ansi = [&](const std::string &req) -> std::variant<Edit_result, Edit_error> {
    auto parsed = parse_edit_request(req);
    if (auto *bad = std::get_if<Edit_error>(&parsed)) return *bad;
    Edit_options o;
    o.index.sql_mode = "ANSI_QUOTES";
    return apply_schema_edits(script, std::get<Edit_request>(parsed), pool(), o);
  };
  EXPECT_EQ("CREATE SCHEMA `my shop`;\nUSE `my shop`;\nCREATE TABLE \"my shop\".t (a INT);\nCREATE SCHEMA other;\n",
            text(ok(ansi(request("", rename_schema("SHOP", "my shop")))), ""));
  EXPECT_EQ("name-taken", failed(ansi(request("", rename_schema("shop", "Other")))).kind);
  EXPECT_EQ("unknown-object", failed(ansi(request("", rename_schema("none", "x")))).kind);
  EXPECT_EQ("bad-request", failed(ansi(request("", rename_schema("/*<msm:p>*/", "x")))).kind);
  EXPECT_EQ("bad-request", failed(ansi(request("", rename_schema("shop", "/*<msm:p>*/a b")))).kind);
  EXPECT_EQ("bad-request", failed(ansi(request("", rename_schema("shop", "a/*<msm:p>*/b")))).kind);
  EXPECT_EQ("bad-request",
            failed(ansi(R"({"format": 1, "edits": [{"op": "rename_schema", "schema": "shop", "new_name": "x", "comment": true}]})"))
                .kind);
}

// msm's schemaName may hold placeholders written against the identifier:
// one name, matched only with the same placeholders.  {S}: the name the
// rename takes; {B}: the bare name in a comment, renamed to the bare one.
TEST(Schema_edit, rename_schema_with_msm_placeholders) {
  const std::string script =
      "-- `{S}`\n"
      "CREATE SCHEMA IF NOT EXISTS {S};\n"
      "USE {S};\n"
      "CREATE TABLE {S}.t (id INT PRIMARY KEY);\n"
      "SELECT * FROM shop.t;\n"
      "SELECT * FROM /*<msm:schema_prefix>*/shop/*<msm:schema_postfix>*/.t;\n"
      "SOURCE 'a.sql';\n";
  const std::string a =
      "-- TABLE `{S}`.`u`, in `{B}`\n"
      "CREATE TABLE {S}.u (id INT, FOREIGN KEY (id) REFERENCES {S}.t (id));\n";
  const std::string from = "/*<msm:schema_prefix>*/shop";
  auto with = [](const std::string &text, const std::string &s, const std::string &bare) {
    return fill(fill(text, "{S}", s), "{B}", bare);
  };
  const Files files{{"a.sql", with(a, from, "shop")}};
  for (const std::string to : {"/*<msm:schema_prefix>*/store", "store"}) {
    const auto r = ok(edit(with(script, from, ""), files, request("shop", rename_schema(from, to, true))));
    EXPECT_EQ(with(script, to, ""), text(r, "")) << to;
    EXPECT_EQ(with(a, to, "store"), text(r, "a.sql")) << to;
  }
  // Placeholders, then a postfix.
  const auto p = ok(edit(with(script, from, ""), files,
                         request("shop", rename_schema("/*<msm:schema_prefix>*/shop/*<msm:schema_postfix>*/",
                                                       "/*<msm:schema_prefix>*/x/*<msm:schema_postfix>*/"))));
  EXPECT_EQ(1u, edit_count(p, ""));
  EXPECT_EQ(0u, edit_count(p, "a.sql"));
  // Dropping the placeholders would merge it with the bare `shop`.
  EXPECT_EQ("name-taken", failed(edit(with(script, from, ""), files, request("shop", rename_schema(from, "shop")))).kind);
}

// Renaming the bare name leaves the request's schema, which has
// placeholders, for the edits after it.
TEST(Schema_edit, rename_bare_schema_keeps_the_request_schema) {
  const std::string script =
      "CREATE SCHEMA /*<msm:p>*/shop;\nUSE /*<msm:p>*/shop;\nCREATE TABLE t (a INT);\nGRANT SELECT ON shop.* TO u;\n";
  const auto r = ok(edit(script, {}, request("shop", rename_schema("shop", "ro") + "," + rename_table("t", "u"))));
  EXPECT_EQ("CREATE SCHEMA /*<msm:p>*/shop;\nUSE /*<msm:p>*/shop;\nCREATE TABLE u (a INT);\nGRANT SELECT ON ro.* TO u;\n",
            text(r, ""));
}

// Later edits name the request's schema by its new name.
TEST(Schema_edit, rename_schema_then_its_table) {
  const std::string script = "USE shop;\nCREATE TABLE t (a INT);\n";
  const auto r = ok(edit(script, {}, request("shop", rename_schema("shop", "store") + "," + rename_table("t", "u"))));
  EXPECT_EQ("USE store;\nCREATE TABLE u (a INT);\n", text(r, ""));
}

TEST(Schema_edit, notes) {
  const std::string script =
      "USE s;\n"
      "CREATE TABLE customer (id INT COMMENT 'every customer');\n"
      "DELIMITER %%\n"
      "CREATE PROCEDURE p()\nBEGIN\n"
      "  PREPARE st FROM 'SELECT id FROM customer';\n"
      "  EXECUTE IMMEDIATE CONCAT('DELETE FROM ', 'customer');\n"
      "END%%\n"
      "DELIMITER ;\n"
      "CREATE REST SERVICE /svc;\n"
      "CREATE REST SCHEMA /sch ON SERVICE /svc FROM s;\n"
      "CREATE REST VIEW /c ON SERVICE /svc SCHEMA /sch AS s.customer;\n";
  const auto r = ok(edit(script, {}, request("s", rename_table("customer", "client"))));
  EXPECT_EQ((std::vector<std::string>{"name-in-string", "name-in-string", "rest-reference"}), note_kinds(r));
  // In the original text: the literals' lines.
  rapidjson::Document d;
  d.Parse(edit_result_json(r, "-", k_dir).c_str());
  EXPECT_EQ(5, d["notes"][0]["start"]["line"].GetInt());
  EXPECT_EQ(6, d["notes"][1]["start"]["line"].GetInt());
  EXPECT_EQ(11, d["notes"][2]["start"]["line"].GetInt());
  EXPECT_STREQ("-", d["notes"][2]["file"].GetString());
  EXPECT_FALSE(d["notes"][2].HasMember("source"));
  // A column's literal must name its table too.
  const auto c = ok(edit(script, {}, request("s", R"({"op": "rename_column", "table": "customer", "column": "id", "new_name": "k"})")));
  EXPECT_EQ(std::vector<std::string>{"name-in-string"}, note_kinds(c));
}

TEST(Schema_edit, self_check_refuses_a_lost_table) {
  // `b` is taken earlier in the script by a table that is dropped: the
  // renamed CREATE TABLE is replaced, then dropped, and the ALTER after
  // it misses its table.
  const std::string script =
      "CREATE TABLE a (x INT);\n"
      "CREATE TABLE b (y INT);\n"
      "DROP TABLE b;\n"
      "ALTER TABLE a ADD COLUMN z INT;\n";
  const auto e = failed(edit(script, {}, request("", rename_table("a", "b"))));
  EXPECT_EQ("self-check", e.kind);
  EXPECT_EQ(0u, e.edit.value());
}

TEST(Schema_edit, notes_of_the_input_are_kept) {
  // A statement the input cannot read stays unread: no refusal.
  const std::string script = "CREATE TABLE a (x INT);\nALTER TABLE missing ADD y INT;\nCREATE TABLE (;\n";
  const auto r = ok(edit(script, {}, request("", rename_table("a", "b"))));
  EXPECT_EQ(2u, r.outline.notes.size());
}

TEST(Schema_edit, error_json) {
  EXPECT_EQ(R"({"error":{"edit":2,"kind":"name-taken","message":"m"}})",
            edit_error_json({2, "name-taken", "m"}));
  EXPECT_EQ(R"({"error":{"edit":null,"kind":"bad-request","message":"m"}})",
            edit_error_json({std::nullopt, "bad-request", "m"}));
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Tables, columns, options, views and routines (PR 2)

namespace mdbls {
namespace {

// A Workbench-style script: banners, two blank lines between tables.
const std::string k_shop =
    "CREATE DATABASE shop;\n"
    "USE shop;\n"
    "\n"
    "-- -----------------------------------------------------\n"
    "-- Table `shop`.`customer`\n"
    "-- -----------------------------------------------------\n"
    "CREATE TABLE `customer` (\n"
    "  `id` INT NOT NULL AUTO_INCREMENT,\n"
    "  `name` VARCHAR(45) NOT NULL,\n"
    "  PRIMARY KEY (`id`)\n"
    ") ENGINE=InnoDB;\n"
    "\n"
    "\n"
    "-- -----------------------------------------------------\n"
    "-- Table `shop`.`orders`\n"
    "-- -----------------------------------------------------\n"
    "CREATE TABLE `orders` (\n"
    "  `id` INT NOT NULL,\n"
    "  `customer_id` INT NOT NULL,\n"
    "  `note` TEXT,\n"
    "  PRIMARY KEY (`id`),\n"
    "  INDEX `ix_note` (`note`(10), `customer_id`),\n"
    "  CONSTRAINT `fk_orders_customer` FOREIGN KEY (`customer_id`) REFERENCES `customer` (`id`)\n"
    ") ENGINE=InnoDB COMMENT='the orders';\n"
    "\n"
    "CREATE VIEW `v_orders` AS SELECT o.id, o.note FROM orders o;\n"
    "\n"
    "DELIMITER $$\n"
    "CREATE PROCEDURE `p1`()\n"
    "BEGIN\n"
    "  SELECT note FROM orders;\n"
    "END$$\n"
    "DELIMITER ;\n";

// `text` with `from` replaced by `to` (once; it must be there).
std::string shop_with_in(std::string text, const std::string &from, const std::string &to) {
  const size_t at = text.find(from);
  EXPECT_NE(std::string::npos, at) << from;
  if (at != std::string::npos) text.replace(at, from.size(), to);
  return text;
}

// k_shop with `from` replaced by `to`.
std::string shop_with(const std::string &from, const std::string &to) { return shop_with_in(k_shop, from, to); }

}  // namespace
}  // namespace mdbls

namespace mdbls {

TEST(Schema_edit, add_table_after_the_last_table) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_table", "table": {"name": "product",
      "columns": [{"name": "id", "type": "UUID", "nullable": false}, {"name": "price", "type": "DECIMAL(10,2)"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}]}})j")));
  // As far from the table before as the tables before are from each
  // other; no banner of its own.
  EXPECT_EQ(shop_with(") ENGINE=InnoDB COMMENT='the orders';\n",
                      ") ENGINE=InnoDB COMMENT='the orders';\n"
                      "\n\n"
                      "CREATE TABLE `product` (\n"
                      "  `id` UUID NOT NULL,\n"
                      "  `price` DECIMAL(10,2),\n"
                      "  PRIMARY KEY (`id`)\n"
                      ");\n"),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"CREATE TABLE `product` (\n  `id` UUID NOT NULL,\n  `price` DECIMAL(10,2),\n  PRIMARY KEY (`id`)\n)"},
            migration(r));
  const Table *t = table(r, "shop", "product");
  ASSERT_NE(nullptr, t);
  EXPECT_EQ(2u, t->columns.size());
  EXPECT_FALSE(t->columns[0].nullable);
}

TEST(Schema_edit, add_table_with_foreign_keys) {
  // An n:m table: both keys go into the CREATE TABLE.
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_table", "table": {"name": "customer_has_orders",
      "columns": [{"name": "customer_id", "type": "INT", "nullable": false}, {"name": "orders_id", "type": "INT", "nullable": false}],
      "indexes": [{"kind": "primary", "columns": ["customer_id", "orders_id"]}],
      "foreign_keys": [
        {"name": "fk_c", "columns": ["customer_id"], "references": {"table": "customer", "columns": ["id"]}},
        {"name": "fk_o", "columns": ["orders_id"], "references": {"table": "orders", "columns": ["id"]}, "on_delete": "cascade"}]}})j")));
  const Table *t = table(r, "shop", "customer_has_orders");
  ASSERT_NE(nullptr, t);
  ASSERT_EQ(2u, t->foreign_keys.size());
  EXPECT_EQ("orders", t->foreign_keys[1].ref_table);
  EXPECT_EQ("CASCADE", t->foreign_keys[1].on_delete);
  EXPECT_NE(std::string::npos, text(r, "").find("CONSTRAINT `fk_o` FOREIGN KEY (`orders_id`) REFERENCES `orders` (`id`) ON DELETE CASCADE"));
}

TEST(Schema_edit, add_table_errors) {
  auto kind = [](const std::string &table) {
    const auto r = edit(k_shop, {}, request("shop", R"j({"op": "add_table", "table": )j" + table + "}"));
    return std::holds_alternative<Edit_error>(r) ? std::get<Edit_error>(r).kind + ": " + std::get<Edit_error>(r).message : "ok";
  };
  EXPECT_EQ("name-taken: a table, view or sequence `Customer` exists", kind(R"j({"name": "Customer", "columns": [{"name": "a", "type": "INT"}]})j"));
  EXPECT_EQ("name-taken: a table, view or sequence `v_orders` exists", kind(R"j({"name": "v_orders", "columns": [{"name": "a", "type": "INT"}]})j"));
  // The viewer shows the message on the column's editor.
  EXPECT_EQ("bad-request: column `price`: `VARCHR(45)` is not a MariaDB data type",
            kind(R"j({"name": "x", "columns": [{"name": "id", "type": "INT"}, {"name": "price", "type": "VARCHR(45)"}]})j"));
  EXPECT_EQ("bad-request", kind(R"j({"name": "x", "columns": [{"name": "d", "type": "INT", "default": "("}]})j").substr(0, 11));
  EXPECT_EQ("bad-request: table `x` has two columns `A`",
            kind(R"j({"name": "x", "columns": [{"name": "a", "type": "INT"}, {"name": "A", "type": "INT"}]})j"));
  EXPECT_EQ("unknown-object: there is no table `nope` to reference",
            kind(R"j({"name": "x", "columns": [{"name": "a", "type": "INT"}], "foreign_keys": [{"columns": ["a"], "references": {"table": "nope", "columns": ["id"]}}]})j"));
  EXPECT_EQ("unknown-object: table `customer` has no column `nope` to reference",
            kind(R"j({"name": "x", "columns": [{"name": "a", "type": "INT"}], "foreign_keys": [{"columns": ["a"], "references": {"table": "customer", "columns": ["nope"]}}]})j"));
  EXPECT_EQ("name-taken: a foreign key `fk_orders_customer` exists on table `orders`",
            kind(R"j({"name": "x", "columns": [{"name": "a", "type": "INT"}], "foreign_keys": [{"name": "fk_orders_customer", "columns": ["a"], "references": {"table": "customer", "columns": ["id"]}}]})j"));
}

TEST(Schema_edit, add_table_in_the_style_of_the_script) {
  // Lower-case keywords (the formatter writes types as keywords), names
  // unquoted, CRLF; no blank line before, as the table before has none.
  const std::string script = "create table a (\r\n  id int\r\n);\r\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_table", "table": {"name": "b",
      "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "order", "type": "INT"}]}})j")));
  EXPECT_EQ("create table a (\r\n  id int\r\n);\r\ncreate table b (\r\n  id int not null,\r\n  `order` int\r\n);\r\n",
            text(r, ""));
}

TEST(Schema_edit, add_table_to_an_empty_script) {
  const auto r = ok(edit("", {}, request("", R"j({"op": "add_table", "table": {"name": "t", "columns": [{"name": "a", "type": "INT"}]}})j")));
  EXPECT_EQ("CREATE TABLE `t` (\n  `a` INT\n);\n", text(r, ""));
  const auto r2 = ok(edit("SET NAMES utf8mb4;", {}, request("", R"j({"op": "add_table", "table": {"name": "t", "columns": [{"name": "a", "type": "INT"}]}})j")));
  EXPECT_EQ("SET NAMES utf8mb4;\n\nCREATE TABLE `t` (\n  `a` INT\n);\n", text(r2, ""));
}

TEST(Schema_edit, drop_table) {
  const std::string script =
      "CREATE TABLE a (id INT PRIMARY KEY);\n"
      "\n"
      "-- Table b\n"
      "DROP TABLE IF EXISTS b;\n"
      "CREATE TABLE b (id INT, a_id INT, FOREIGN KEY (a_id) REFERENCES a (id));\n"
      "CREATE INDEX ix_b ON b (id);\n"
      "ALTER TABLE b ADD COLUMN c INT;\n"
      "CREATE TRIGGER tb BEFORE INSERT ON b FOR EACH ROW SET NEW.c = 1;\n"
      "\n"
      "CREATE VIEW v AS SELECT id FROM b;\n"
      "INSERT INTO b VALUES (1, 1, 1);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_table", "table": "b"})j")));
  EXPECT_EQ(
      "CREATE TABLE a (id INT PRIMARY KEY);\n"
      "\n"
      "CREATE VIEW v AS SELECT id FROM b;\n"
      "INSERT INTO b VALUES (1, 1, 1);\n",
      text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"DROP TABLE `b`"}, migration(r));
  EXPECT_EQ((std::vector<std::string>{"still-referenced", "still-referenced"}), note_kinds(r));
  EXPECT_EQ(nullptr, table(r, "", "b"));
  // A table another one references stays.
  const auto e = failed(edit(script, {}, request("", R"j({"op": "drop_table", "table": "a"})j")));
  EXPECT_EQ("referenced", e.kind);
  // Unless an earlier edit of the request dropped that one.
  const auto r2 = ok(edit(script, {}, request("", R"j({"op": "drop_table", "table": "b"}, {"op": "drop_table", "table": "a"})j")));
  EXPECT_EQ("CREATE VIEW v AS SELECT id FROM b;\nINSERT INTO b VALUES (1, 1, 1);\n", text(r2, ""));
}

TEST(Schema_edit, add_column) {
  // After the last column, before the keys.
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_column", "table": "orders", "column": {"name": "total", "type": "DECIMAL(10,2)", "nullable": false}})j")));
  EXPECT_EQ(shop_with("  `note` TEXT,\n", "  `note` TEXT,\n  `total` DECIMAL(10,2) NOT NULL,\n"), text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` ADD COLUMN `total` DECIMAL(10,2) NOT NULL"}, migration(r));
  // After a column, first.
  const auto r2 = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_column", "table": "orders", "column": {"name": "x", "type": "INT"}, "after": "id"},
      {"op": "add_column", "table": "orders", "column": {"name": "y", "type": "INT"}, "first": true})j")));
  EXPECT_EQ(shop_with("  `id` INT NOT NULL,\n  `customer_id`", "  `y` INT,\n  `id` INT NOT NULL,\n  `x` INT,\n  `customer_id`"), text(r2, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `orders` ADD COLUMN `x` INT AFTER `id`", "ALTER TABLE `orders` ADD COLUMN `y` INT FIRST"}),
            migration(r2));
  // A table on one line, the last element a column.
  const auto r3 = ok(edit("CREATE TABLE t (a INT, b INT);\n", {}, request("", R"j({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT"}},
      {"op": "add_column", "table": "t", "column": {"name": "d", "type": "INT"}, "after": "a"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, d INT, b INT, c INT);\n", text(r3, ""));
  // The last element followed by a comment, the parenthesis on its line.
  const auto r4 = ok(edit("CREATE TABLE t (\n  a INT -- the a\n);\nCREATE TABLE u (\n  a INT);\n", {},
                         request("", R"j({"op": "add_column", "table": "t", "column": {"name": "b", "type": "INT"}},
      {"op": "add_column", "table": "u", "column": {"name": "b", "type": "INT"}})j")));
  EXPECT_EQ("CREATE TABLE t (\n  a INT, -- the a\n  b INT\n);\nCREATE TABLE u (\n  a INT,\n  b INT);\n", text(r4, ""));
}

TEST(Schema_edit, add_column_after_one_an_alter_table_added) {
  const std::string script =
      "CREATE TABLE t (a INT, b INT);\n"
      "ALTER TABLE t ADD COLUMN c INT;\n"
      "SELECT 1;\n";
  // No `after`: after the table's last column, which the ALTER TABLE adds.
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_column", "table": "t", "column": {"name": "d", "type": "INT"}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT;\nALTER TABLE t ADD COLUMN d INT AFTER c;\nSELECT 1;\n",
            text(r, ""));
  const Table *t = table(r, "", "t");
  ASSERT_NE(nullptr, t);
  EXPECT_EQ("d", t->columns.back().name);
}

TEST(Schema_edit, add_column_errors) {
  auto kind = [](const std::string &edit_json) {
    const auto r = edit(k_shop, {}, request("shop", edit_json));
    return std::holds_alternative<Edit_error>(r) ? std::get<Edit_error>(r).kind : "ok";
  };
  EXPECT_EQ("unknown-object", kind(R"j({"op": "add_column", "table": "nope", "column": {"name": "x", "type": "INT"}})j"));
  EXPECT_EQ("name-taken", kind(R"j({"op": "add_column", "table": "orders", "column": {"name": "NOTE", "type": "INT"}})j"));
  EXPECT_EQ("unknown-object", kind(R"j({"op": "add_column", "table": "orders", "column": {"name": "x", "type": "INT"}, "after": "nope"})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "add_column", "table": "orders", "column": {"name": "x", "type": "INTEGRAL"}})j"));
}

TEST(Schema_edit, add_column_to_a_sliced_include) {
  // The slice's end moves past the longer text.
  const std::string tables = "-- tables\nCREATE TABLE t (\n  a INT\n);\n-- end\n";
  const std::string script = "SOURCE 'tables.sql'[ln2:ln4];\n";
  const auto r = ok(edit(script, {{"tables.sql", tables}},
                         request("", R"j({"op": "add_column", "table": "t", "column": {"name": "b", "type": "INT"}})j")));
  EXPECT_EQ("-- tables\nCREATE TABLE t (\n  a INT,\n  b INT\n);\n-- end\n", text(r, "tables.sql"));
  EXPECT_EQ("SOURCE 'tables.sql'[ln2:ln5];\n", text(r, ""));
}

TEST(Schema_edit, modify_column) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "orders", "column": "note",
      "new_column": {"name": "note", "type": "VARCHAR(200)", "comment": "free text"}})j")));
  EXPECT_EQ(shop_with("  `note` TEXT,\n", "  `note` VARCHAR(200) COMMENT 'free text',\n"), text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` MODIFY COLUMN `note` VARCHAR(200) COMMENT 'free text'"}, migration(r));
  // A new name: also a rename, references included.
  const auto r2 = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "orders", "column": "note",
      "new_column": {"name": "remark", "type": "TEXT"}})j")));
  EXPECT_NE(std::string::npos, text(r2, "").find("  `remark` TEXT,\n"));
  EXPECT_NE(std::string::npos, text(r2, "").find("INDEX `ix_note` (`remark`(10), `customer_id`)"));
  EXPECT_NE(std::string::npos, text(r2, "").find("SELECT o.id, o.remark FROM orders o"));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` CHANGE COLUMN `note` `remark` TEXT"}, migration(r2));
}

TEST(Schema_edit, modify_column_keeps_its_key_and_check) {
  const std::string script = "CREATE TABLE t (id INT PRIMARY KEY, j TEXT CHECK (JSON_VALID(j)));\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "modify_column", "table": "t", "column": "id", "new_column": {"name": "id", "type": "BIGINT"}},
      {"op": "modify_column", "table": "t", "column": "j", "new_column": {"name": "j", "type": "LONGTEXT"}})j")));
  EXPECT_EQ("CREATE TABLE t (id BIGINT PRIMARY KEY, j LONGTEXT CHECK (JSON_VALID(j)));\n", text(r, ""));
}

// `after` or `first` moves the column: its element of the CREATE TABLE,
// with the comments on its lines, and a full MODIFY COLUMN with the place.
TEST(Schema_edit, modify_column_moves) {
  const std::string script = "CREATE TABLE t (\n  a INT,\n  b INT, -- the b\n  c INT\n);\n";
  auto move = [&](const std::string &column, const std::string &type, const std::string &place) {
    return ok(edit(script, {}, request("", R"j({"op": "modify_column", "table": "t", "column": ")j" + column +
                                               R"j(", "new_column": {"name": ")j" + column + R"j(", "type": ")j" + type +
                                               R"j("}, )j" + place + "}")));
  };
  // Changed and moved: one MODIFY; the comment stays with `b`.
  const auto r = move("c", "BIGINT", R"("first": true)");
  EXPECT_EQ("CREATE TABLE t (\n  c BIGINT,\n  a INT,\n  b INT -- the b\n);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` BIGINT FIRST"}, migration(r));
  // Only moved: still the whole definition.
  const auto r2 = move("a", "INT", R"("after": "b")");
  EXPECT_EQ("CREATE TABLE t (\n  b INT, -- the b\n  a INT,\n  c INT\n);\n", text(r2, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `a` INT AFTER `b`"}, migration(r2));
  const auto r3 = move("a", "INT", R"("after": "C")");
  EXPECT_EQ("CREATE TABLE t (\n  b INT, -- the b\n  c INT,\n  a INT\n);\n", text(r3, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `a` INT AFTER `c`"}, migration(r3));
  const Table *t = table(r3, "", "t");
  ASSERT_NE(nullptr, t);
  EXPECT_EQ("a", t->columns[2].name);
  // Every item's comment goes with it, the last one's too, and to the end.
  const std::string commented = "CREATE TABLE t (\n  a INT, -- a\n  b INT, -- b\n  c INT -- c\n);\n";
  auto moved = [&](const std::string &column, const std::string &place) {
    return text(ok(edit(commented, {}, request("", R"j({"op": "modify_column", "table": "t", "column": ")j" + column +
                                                       R"j(", "new_column": {"name": ")j" + column +
                                                       R"j(", "type": "INT"}, )j" + place + "}"))),
                "");
  };
  EXPECT_EQ("CREATE TABLE t (\n  c INT, -- c\n  a INT, -- a\n  b INT -- b\n);\n", moved("c", R"("first": true)"));
  EXPECT_EQ("CREATE TABLE t (\n  b INT, -- b\n  c INT, -- c\n  a INT -- a\n);\n", moved("a", R"("after": "c")"));
  EXPECT_EQ("CREATE TABLE t (\n  a INT, -- a\n  c INT, -- c\n  b INT -- b\n);\n", moved("c", R"("after": "a")"));
}

// A column whose last definition is an ALTER TABLE clause gets its place
// there, in place of the one it had.
TEST(Schema_edit, modify_column_moves_in_alter_table) {
  const std::string script =
      "CREATE TABLE t (a INT, b INT, c INT);\n"
      "ALTER TABLE t ADD COLUMN d INT AFTER a;\n"
      "ALTER TABLE t CHANGE c c2 INT FIRST;\n"
      "ALTER TABLE t MODIFY b BIGINT;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "modify_column", "table": "t", "column": "c2",
      "new_column": {"name": "c3", "type": "INT"}, "after": "d"},
      {"op": "modify_column", "table": "t", "column": "d", "new_column": {"name": "d", "type": "INT"}, "first": true},
      {"op": "modify_column", "table": "t", "column": "b", "new_column": {"name": "b", "type": "BIGINT"}, "first": true})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT, b INT, c INT);\n"
      "ALTER TABLE t ADD COLUMN d INT AFTER a;\n"
      "ALTER TABLE t CHANGE c c3 INT AFTER d;\n"
      "ALTER TABLE t MODIFY b BIGINT;\n"
      "ALTER TABLE t MODIFY COLUMN d INT FIRST;\n"
      "ALTER TABLE t MODIFY COLUMN b BIGINT FIRST;\n",
      text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` CHANGE COLUMN `c2` `c3` INT AFTER `d`",
                                      "ALTER TABLE `t` MODIFY COLUMN `d` INT FIRST",
                                      "ALTER TABLE `t` MODIFY COLUMN `b` BIGINT FIRST"}),
            migration(r));
  // Where the column's definition cannot take the place (ADD COLUMN of a
  // list; a column it goes after that a later clause or statement adds):
  // a MODIFY of its own after the statement that defines that column, as
  // add_column does, without the column's key.
  auto moved = [](const std::string &before, const std::string &column, const std::string &place) {
    return text(ok(edit(before, {}, request("", R"j({"op": "modify_column", "table": "t", "column": ")j" + column +
                                                    R"j(", "new_column": {"name": ")j" + column +
                                                    R"j(", "type": "INT", "nullable": false}, )j" + place + "}"))),
                "");
  };
  EXPECT_EQ("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN (e INT, f INT NOT NULL);\n"
            "ALTER TABLE t MODIFY COLUMN f INT NOT NULL FIRST;\n",
            moved("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN (e INT, f INT);\n", "f", R"("first": true)"));
  EXPECT_EQ("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN d INT NOT NULL;\nALTER TABLE t ADD COLUMN x INT AFTER a;\n"
            "ALTER TABLE t MODIFY COLUMN d INT NOT NULL AFTER x;\n",
            moved("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN d INT;\nALTER TABLE t ADD COLUMN x INT AFTER a;\n",
                  "d", R"("after": "x")"));
  EXPECT_EQ("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN d INT NOT NULL, ADD COLUMN x INT;\n"
            "ALTER TABLE t MODIFY COLUMN d INT NOT NULL AFTER x;\n",
            moved("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN d INT, ADD COLUMN x INT;\n", "d",
                  R"("after": "x")"));
  EXPECT_EQ("CREATE TABLE t (id INT NOT NULL PRIMARY KEY, a INT);\nALTER TABLE t ADD COLUMN x INT;\n"
            "ALTER TABLE t MODIFY COLUMN id INT NOT NULL AFTER x;\n",
            moved("CREATE TABLE t (id INT PRIMARY KEY, a INT);\nALTER TABLE t ADD COLUMN x INT;\n", "id",
                  R"("after": "x")"));
}

// The Table Editor's pattern on a table ALTER TABLEs built: a move, then
// a column added after the same one.  Each new statement goes after the
// table's last one, so a later statement does not move the columns again.
TEST(Schema_edit, modify_column_moves_then_add_column) {
  const std::string script =
      "CREATE TABLE `t` (`a` INT NOT NULL, `b` VARCHAR(20), PRIMARY KEY (`a`));\n"
      "ALTER TABLE `t` ADD COLUMN `c` DATETIME, ADD KEY `ix_c` (`c`);\n"
      "ALTER TABLE `t` ADD COLUMN (`d` DECIMAL(10,2) NOT NULL DEFAULT 0.00, `e` TEXT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "modify_column", "table": "t", "column": "a",
      "new_column": {"name": "a", "type": "INT", "nullable": false}, "after": "e"},
      {"op": "add_column", "table": "t", "column": {"name": "added", "type": "INT"}, "after": "e"})j")));
  EXPECT_EQ(script + "ALTER TABLE `t` MODIFY COLUMN `a` INT NOT NULL AFTER `e`;\n"
                     "ALTER TABLE `t` ADD COLUMN `added` INT AFTER `e`;\n",
            text(r, ""));
  const Table *t = table(r, "", "t");
  ASSERT_NE(nullptr, t);
  std::vector<std::string> names;
  for (const auto &c : t->columns) names.push_back(c.name);
  EXPECT_EQ((std::vector<std::string>{"b", "c", "d", "e", "added", "a"}), names);
}

// A column of ADD COLUMN (a INT, b INT) is dropped from the list; the last
// one takes the clause.
TEST(Schema_edit, drop_column_from_an_add_column_list) {
  const std::string script = "CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN (d INT, e TEXT), ADD COLUMN f INT;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_column", "table": "t", "column": "e"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN (d INT), ADD COLUMN f INT;\n", text(r, ""));
  const auto r2 = ok(edit(script, {}, request("", R"j({"op": "drop_column", "table": "t", "column": "e"},
      {"op": "drop_column", "table": "t", "column": "d"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN f INT;\n", text(r2, ""));
}

// Clauses that place a column AFTER the dropped one place it where the
// dropped column was: after the column before it then, or FIRST.
TEST(Schema_edit, drop_column_moves_places_after_it) {
  auto dropped = [](const std::string &script, const std::string &column) {
    return text(ok(edit(script, {}, request("", R"j({"op": "drop_column", "table": "t", "column": ")j" + column +
                                                     R"j("})j"))),
                "");
  };
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN f INT AFTER a;\n",
            dropped("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN e INT AFTER a;\n"
                    "ALTER TABLE t ADD COLUMN f INT AFTER e;\n",
                    "e"));
  EXPECT_EQ("CREATE TABLE t (b INT, c INT);\nALTER TABLE t MODIFY COLUMN c INT FIRST;\n",
            dropped("CREATE TABLE t (a INT, b INT, c INT);\nALTER TABLE t MODIFY COLUMN c INT AFTER a;\n", "a"));
  // In the same statement, the place the clauses before it left.
  EXPECT_EQ("CREATE TABLE t (a INT, b INT, c INT);\nALTER TABLE t MODIFY COLUMN b INT AFTER a, ADD COLUMN f INT AFTER b;\n",
            dropped("CREATE TABLE t (a INT, b INT, c INT);\n"
                    "ALTER TABLE t ADD COLUMN e INT AFTER a, MODIFY COLUMN b INT AFTER a, ADD COLUMN f INT AFTER e;\n",
                    "e"));
}

// A later clause placing a column AFTER the moved one would follow it to
// its new place: the move goes in a statement after them.
TEST(Schema_edit, modify_column_moves_an_anchor_of_later_clauses) {
  const auto r = ok(edit("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT AFTER b;\n", {},
                         request("", R"j({"op": "modify_column", "table": "t", "column": "b",
      "new_column": {"name": "b", "type": "INT"}, "first": true})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT AFTER b;\n"
            "ALTER TABLE t MODIFY COLUMN b INT FIRST;\n",
            text(r, ""));
  // A dropped anchor of a MODIFY: its place leaves the moved column out.
  const auto d = ok(edit("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT FIRST;\n"
                         "ALTER TABLE t MODIFY c INT AFTER a;\n",
                         {}, request("", R"j({"op": "drop_column", "table": "t", "column": "a"})j")));
  EXPECT_EQ("CREATE TABLE t (b INT);\nALTER TABLE t ADD COLUMN c INT FIRST;\nALTER TABLE t MODIFY c INT FIRST;\n",
            text(d, ""));
}

TEST(Schema_edit, modify_column_move_requests) {
  const std::string script = "CREATE TABLE t (a INT, b INT, c INT);\n";
  auto refused = [&](const std::string &place, const std::string &name = "b") {
    return failed(edit(script, {}, request("", R"j({"op": "modify_column", "table": "t", "column": "b",
        "new_column": {"name": ")j" + name + R"j(", "type": "INT"}, )j" + place + "}")));
  };
  EXPECT_EQ("bad-request", refused(R"("after": "a", "first": true)").kind);
  EXPECT_EQ("bad-request", refused(R"("after": "B")").kind);
  EXPECT_EQ("bad-request", refused(R"("after": "b2")", "b2").kind);
  EXPECT_EQ("bad-request", refused(R"("first": 1)").kind);
  const auto e = refused(R"("after": "x")");
  EXPECT_EQ("unknown-object", e.kind);
  EXPECT_EQ("table `t` has no column `x`", e.message);
  rapidjson::Document d;
  d.Parse(edit_ops_json().c_str());
  ASSERT_TRUE(d.HasMember("column_moves"));
  EXPECT_TRUE(d["column_moves"].GetBool());
}

// A column a foreign key uses keeps the key when its type stays: moved,
// commented or made NOT NULL, MariaDB changes it with the key in place,
// without copying the table to add the key back.
TEST(Schema_edit, modify_column_keeps_foreign_keys_when_its_type_stays) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "orders", "column": "customer_id",
      "new_column": {"name": "customer_id", "type": "INT", "nullable": false, "comment": "who"}, "first": true},
      {"op": "modify_column", "table": "customer", "column": "id",
      "new_column": {"name": "id", "type": "INT", "nullable": false, "auto_increment": true}, "after": "name"})j")));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `orders` MODIFY COLUMN `customer_id` INT NOT NULL COMMENT 'who' FIRST",
                                      "ALTER TABLE `customer` MODIFY COLUMN `id` INT NOT NULL AUTO_INCREMENT AFTER `name`"}),
            migration(r));
  // A new type, or a rename, still takes the keys off and back; so does a
  // new type sent with the outline's column_type of the old one.
  const auto r3 = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "orders", "column": "customer_id",
      "new_column": {"name": "customer_id", "type": "BIGINT", "column_type": "int(11)"}})j")));
  EXPECT_EQ(3u, migration(r3).size());
  // A rename:
  const auto r2 = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "orders", "column": "customer_id",
      "new_column": {"name": "client_id", "type": "INT", "nullable": false}})j")));
  EXPECT_EQ(3u, migration(r2).size());
}

TEST(Schema_edit, modify_column_used_by_foreign_keys) {
  // MariaDB refuses to change a column a foreign key uses (1833): the keys
  // go before and come back after.
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "modify_column", "table": "customer", "column": "id",
      "new_column": {"name": "id", "type": "BIGINT", "nullable": false, "auto_increment": true}})j")));
  EXPECT_EQ((std::vector<std::string>{
                "ALTER TABLE `orders` DROP FOREIGN KEY `fk_orders_customer`",
                "ALTER TABLE `customer` MODIFY COLUMN `id` BIGINT NOT NULL AUTO_INCREMENT",
                "ALTER TABLE `orders` ADD CONSTRAINT `fk_orders_customer` FOREIGN KEY (`customer_id`) REFERENCES `customer` (`id`)"}),
            migration(r));
}

TEST(Schema_edit, drop_column) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "drop_column", "table": "orders", "column": "note"})j")));
  // Its key part goes; the index stays with the other one.
  EXPECT_EQ(shop_with("  `note` TEXT,\n  PRIMARY KEY (`id`),\n  INDEX `ix_note` (`note`(10), `customer_id`),\n",
                      "  PRIMARY KEY (`id`),\n  INDEX `ix_note` (`customer_id`),\n"),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` DROP COLUMN `note`"}, migration(r));
  // The view and the procedure still select it.
  EXPECT_EQ((std::vector<std::string>{"still-referenced", "still-referenced"}), note_kinds(r));
  EXPECT_EQ("referenced", failed(edit(k_shop, {}, request("shop", R"j({"op": "drop_column", "table": "orders", "column": "customer_id"})j"))).kind);
  EXPECT_EQ("referenced", failed(edit(k_shop, {}, request("shop", R"j({"op": "drop_column", "table": "customer", "column": "id"})j"))).kind);
  EXPECT_EQ("bad-request", failed(edit("CREATE TABLE t (a INT);", {}, request("", R"j({"op": "drop_column", "table": "t", "column": "a"})j"))).kind);
}

TEST(Schema_edit, drop_column_from_every_statement) {
  const std::string script =
      "CREATE TABLE t (a INT, b INT, KEY (b), KEY ab (a, b));\n"
      "ALTER TABLE t ADD COLUMN c INT, ADD INDEX ix_c (c);\n"
      "ALTER TABLE t MODIFY b BIGINT;\n"
      "CREATE INDEX ix_bc ON t (b, c);\n"
      "CREATE INDEX ix_b ON t (b);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_column", "table": "t", "column": "b"})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT, KEY ab (a));\n"
      "ALTER TABLE t ADD COLUMN c INT, ADD INDEX ix_c (c);\n"
      "CREATE INDEX ix_bc ON t (c);\n",
      text(r, ""));
  const Table *t = table(r, "", "t");
  ASSERT_NE(nullptr, t);
  EXPECT_EQ(2u, t->columns.size());
}

TEST(Schema_edit, set_table_options) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "set_table_options", "table": "orders",
      "options": {"comment": "all the orders", "engine": null, "row_format": "DYNAMIC"}})j")));
  EXPECT_EQ(shop_with(") ENGINE=InnoDB COMMENT='the orders';", ") COMMENT='all the orders' ROW_FORMAT=DYNAMIC;"), text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` COMMENT='all the orders' ROW_FORMAT=DYNAMIC"}, migration(r));
  EXPECT_EQ(std::vector<std::string>{"no-migration"}, note_kinds(r));
  // A table without options gets them after its column list.
  const auto r2 = ok(edit("create table t (a int);\n", {}, request("", R"j({"op": "set_table_options", "table": "t", "options": {"engine": "Aria", "charset": "utf8mb4"}})j")));
  EXPECT_EQ("create table t (a int) engine=Aria default charset=utf8mb4;\n", text(r2, ""));
}

TEST(Schema_edit, add_and_drop_view) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_view", "view": {"name": "view1", "definition": "SELECT 1"}})j")));
  EXPECT_EQ(shop_with("FROM orders o;\n", "FROM orders o;\n\nCREATE VIEW `view1` AS SELECT 1;\n"), text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"CREATE VIEW `view1` AS SELECT 1"}, migration(r));
  EXPECT_EQ("bad-request", failed(edit(k_shop, {}, request("shop", R"j({"op": "add_view", "view": {"name": "view1", "definition": "SELECT FROM"}})j"))).kind);
  EXPECT_EQ("name-taken", failed(edit(k_shop, {}, request("shop", R"j({"op": "add_view", "view": {"name": "orders", "definition": "SELECT 1"}})j"))).kind);

  const auto r2 = ok(edit(k_shop, {}, request("shop", R"j({"op": "drop_view", "view": "v_orders"})j")));
  EXPECT_EQ(shop_with("CREATE VIEW `v_orders` AS SELECT o.id, o.note FROM orders o;\n\n", ""), text(r2, ""));
  EXPECT_EQ(std::vector<std::string>{"DROP VIEW `v_orders`"}, migration(r2));
}

TEST(Schema_edit, add_routine_in_the_delimiter_block) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_routine", "routine": {"name": "routine1", "kind": "procedure", "body": "BEGIN\nEND"}},
      {"op": "add_routine", "routine": {"name": "f1", "kind": "function", "parameters": [{"name": "a", "type": "INT"}], "returns": "INT", "deterministic": true, "body": "RETURN a + 1"}})j")));
  EXPECT_EQ(shop_with("END$$\n", "END$$\nCREATE PROCEDURE `routine1`()\nBEGIN\nEND$$\n"
                                 "CREATE FUNCTION `f1`(`a` INT) RETURNS INT DETERMINISTIC RETURN a + 1$$\n"),
            text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"CREATE PROCEDURE `routine1`()\nBEGIN\nEND",
                                      "CREATE FUNCTION `f1`(`a` INT) RETURNS INT DETERMINISTIC RETURN a + 1"}),
            migration(r));
  EXPECT_EQ((std::vector<std::string>{"routine-created", "routine-created"}), note_kinds(r));
  // Only a routine of its own kind takes the name.
  EXPECT_EQ("name-taken",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "add_routine", "routine": {"name": "P1", "kind": "procedure", "body": "SELECT 1"}})j"))).kind);
  ok(edit(k_shop, {}, request("shop", R"j({"op": "add_routine", "routine": {"name": "P1", "kind": "function", "returns": "INT", "body": "RETURN 1"}})j")));
  EXPECT_EQ("bad-request",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "add_routine", "routine": {"name": "r", "kind": "procedure", "body": "BEGIN SELECT FROM; END"}})j"))).kind);
}

TEST(Schema_edit, add_routine_in_a_new_delimiter_block) {
  const std::string script = "CREATE TABLE t (a INT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_routine", "routine": {"name": "p", "kind": "procedure", "body": "BEGIN\n  SELECT a FROM t;\nEND"}})j")));
  // Names unquoted, as the script writes them.
  EXPECT_EQ("CREATE TABLE t (a INT);\nDELIMITER $$\nCREATE PROCEDURE p()\nBEGIN\n  SELECT a FROM t;\nEND$$\nDELIMITER ;\n", text(r, ""));
  // A body without a semicolon needs no block.
  const auto r2 = ok(edit(script, {}, request("", R"j({"op": "add_routine", "routine": {"name": "p", "kind": "procedure", "body": "SELECT 1"}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nCREATE PROCEDURE p() SELECT 1;\n", text(r2, ""));
}

TEST(Schema_edit, drop_routine) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "drop_routine", "routine": "p1"})j")));
  // Its DELIMITER block, left empty, goes too.
  EXPECT_EQ(shop_with("\nDELIMITER $$\nCREATE PROCEDURE `p1`()\nBEGIN\n  SELECT note FROM orders;\nEND$$\nDELIMITER ;\n", ""),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"DROP PROCEDURE `p1`"}, migration(r));
  EXPECT_EQ("unknown-object", failed(edit(k_shop, {}, request("shop", R"j({"op": "drop_routine", "routine": "p1", "kind": "function"})j"))).kind);
}

TEST(Schema_edit, drop_routine_keeps_the_block_above_its_drop) {
  // The DROP ... IF EXISTS above the block bounds it: the block before
  // keeps its closing DELIMITER line.
  const std::string before =
      "CREATE TABLE t (a INT);\n"
      "DELIMITER $$\n"
      "CREATE PROCEDURE a()\nBEGIN\n  SELECT 1;\nEND$$\n"
      "DELIMITER ;\n";
  const std::string script = before +
                             "\n"
                             "DROP PROCEDURE IF EXISTS b;\n"
                             "DELIMITER $$\n"
                             "CREATE PROCEDURE b()\nBEGIN\n  SELECT 2;\nEND$$\n"
                             "DELIMITER ;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_routine", "routine": "b"})j")));
  EXPECT_EQ(before, text(r, ""));
}

TEST(Schema_edit, rename_column_in_a_key_part_with_a_prefix_length) {
  const auto r = ok(edit("CREATE TABLE t (a TEXT, b INT, INDEX ix (a(10), b));\n", {},
                         request("", R"j({"op": "rename_column", "table": "t", "column": "a", "new_name": "z"})j")));
  EXPECT_EQ("CREATE TABLE t (z TEXT, b INT, INDEX ix (z(10), b));\n", text(r, ""));
}

TEST(Schema_edit, renames_reach_the_drop_before_the_create) {
  // MSM writes Section 150 to run on every deployment: drop, then create.
  // A DROP left under the old name breaks the second deployment.
  const std::string script =
      "USE shop;\n"
      "DELIMITER %%\n"
      "\n"
      "DROP PROCEDURE IF EXISTS `count_customers`%%\n"
      "DROP PROCEDURE IF EXISTS shop.count_customers%%\n"
      "DROP FUNCTION IF EXISTS `count_customers`%%\n"
      "CREATE PROCEDURE `count_customers`()\n"
      "BEGIN\n"
      "    SELECT COUNT(*) AS `customers` FROM `customer`;\n"
      "END%%\n"
      "\n"
      "DELIMITER ;\n";
  const auto r = ok(edit(script, {}, request("shop", R"j({"op": "rename_routine", "routine": "count_customers",
      "new_name": "count_clients", "kind": "procedure"})j")));
  // A DROP FUNCTION is not a reference of the procedure.
  EXPECT_EQ(
      "USE shop;\n"
      "DELIMITER %%\n"
      "\n"
      "DROP PROCEDURE IF EXISTS `count_clients`%%\n"
      "DROP PROCEDURE IF EXISTS shop.count_clients%%\n"
      "DROP FUNCTION IF EXISTS `count_customers`%%\n"
      "CREATE PROCEDURE `count_clients`()\n"
      "BEGIN\n"
      "    SELECT COUNT(*) AS `customers` FROM `customer`;\n"
      "END%%\n"
      "\n"
      "DELIMITER ;\n",
      text(r, ""));
  // msm takes the DROP of the old name from the migration.
  ASSERT_FALSE(migration(r).empty());
  EXPECT_EQ("DROP PROCEDURE `count_customers`", migration(r)[0]);

  const auto f = ok(edit("DROP FUNCTION IF EXISTS f;\nCREATE FUNCTION f() RETURNS INT RETURN 1;\nDROP PROCEDURE IF EXISTS f;\n", {},
                         request("", R"j({"op": "rename_routine", "routine": "f", "new_name": "g"})j")));
  EXPECT_EQ("DROP FUNCTION IF EXISTS g;\nCREATE FUNCTION g() RETURNS INT RETURN 1;\nDROP PROCEDURE IF EXISTS f;\n", text(f, ""));

  const auto v = ok(edit("DROP VIEW IF EXISTS `v`;\nCREATE VIEW `v` AS SELECT 1;\n", {},
                         request("", R"j({"op": "rename_view", "view": "v", "new_name": "w"})j")));
  EXPECT_EQ("DROP VIEW IF EXISTS `w`;\nCREATE VIEW `w` AS SELECT 1;\n", text(v, ""));

  // A Workbench export.
  const auto t = ok(edit("DROP TABLE IF EXISTS `mydb`.`t` ;\nCREATE TABLE IF NOT EXISTS `mydb`.`t` (`a` INT);\n", {},
                         request("mydb", R"j({"op": "rename_table", "table": "t", "new_name": "u"})j")));
  EXPECT_EQ("DROP TABLE IF EXISTS `mydb`.`u` ;\nCREATE TABLE IF NOT EXISTS `mydb`.`u` (`a` INT);\n", text(t, ""));
}

TEST(Schema_edit, a_routine_rename_leaves_triggers_and_events_of_its_name) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE PROCEDURE x() SELECT 1;\n"
      "DROP TRIGGER IF EXISTS x;\n"
      "CREATE TRIGGER x BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "DROP EVENT IF EXISTS x;\n"
      "ALTER EVENT x DISABLE;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_routine", "routine": "x", "new_name": "y"})j")));
  EXPECT_EQ(1u, edit_count(r, ""));
  EXPECT_NE(std::string::npos, text(r, "").find("CREATE PROCEDURE y()"));
}

TEST(Schema_edit, string_literals_follow_the_sql_mode) {
  const std::string request_json =
      R"j({"op": "add_column", "table": "t", "column": {"name": "b", "type": "INT", "comment": "C:\\dir 'x'"}})j";
  const auto r = ok(edit("CREATE TABLE t (\n  a INT\n);\n", {}, request("", request_json)));
  EXPECT_NE(std::string::npos, text(r, "").find(R"(b INT COMMENT 'C:\\dir ''x'')")) << text(r, "");
  const auto n = ok(edit("SET sql_mode = 'NO_BACKSLASH_ESCAPES';\nCREATE TABLE t (\n  a INT\n);\n", {},
                         request("", request_json)));
  EXPECT_NE(std::string::npos, text(n, "").find(R"(b INT COMMENT 'C:\dir ''x'')")) << text(n, "");
}

TEST(Schema_edit, modify_column_compares_strings_by_the_sql_mode) {
  const auto parsed = parse_edit_request(request("", R"j({"op": "modify_column", "table": "t", "column": "a",
      "new_column": {"name": "a", "type": "ENUM('a\\',   'b')", "default": "CONCAT('a\\',   'b')"}})j"));
  ASSERT_TRUE(std::holds_alternative<Edit_request>(parsed));
  Edit_options o;
  o.index.sql_mode = "NO_BACKSLASH_ESCAPES";
  const auto r = ok(apply_schema_edits("CREATE TABLE t (a INT, b INT);\n", std::get<Edit_request>(parsed), pool(), o));
  EXPECT_NE(std::string::npos, text(r, "").find(R"(ENUM('a\',)")) << text(r, "");
}

TEST(Schema_edit, rename_routine_to_a_name_of_the_other_kind) {
  // MariaDB keeps procedures and functions apart: the name is free.
  const std::string script = "CREATE PROCEDURE p() SELECT 1;\nCREATE FUNCTION f() RETURNS INT RETURN 1;\nCALL p();\n";
  EXPECT_EQ("CREATE PROCEDURE f() SELECT 1;\nCREATE FUNCTION f() RETURNS INT RETURN 1;\nCALL f();\n",
            text(ok(edit(script, {}, request("", R"j({"op": "rename_routine", "routine": "p", "new_name": "f"})j"))), ""));
  EXPECT_EQ("name-taken",
            failed(edit(script + "CREATE PROCEDURE q() SELECT 1;\n", {},
                        request("", R"j({"op": "rename_routine", "routine": "p", "new_name": "q"})j"))).kind);
}

TEST(Schema_edit, an_undo_request) {
  // The viewer's undo of "add a column, a foreign key on it": in reverse.
  const auto added = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_column", "table": "orders", "column": {"name": "customer_id2", "type": "INT", "nullable": false}})j")));
  const std::string script = text(added, "");
  const auto r = ok(edit(script, {}, request("shop", R"j({"op": "drop_column", "table": "orders", "column": "customer_id2"})j")));
  EXPECT_EQ(k_shop, text(r, ""));
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Indexes and foreign keys (PR 3)

namespace mdbls {

TEST(Schema_edit, add_index) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_index", "table": "orders",
      "index": {"name": "fk_x_UNIQUE", "kind": "unique", "columns": ["customer_id"]}})j")));
  // After the last index.
  EXPECT_EQ(shop_with("  INDEX `ix_note` (`note`(10), `customer_id`),\n",
                      "  INDEX `ix_note` (`note`(10), `customer_id`),\n  UNIQUE INDEX `fk_x_UNIQUE` (`customer_id`),\n"),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` ADD UNIQUE INDEX `fk_x_UNIQUE` (`customer_id`)"}, migration(r));
  // A primary key after the columns; key parts with lengths and order.
  const auto r2 = ok(edit("CREATE TABLE t (a TEXT, b INT);\n", {}, request("", R"j({"op": "add_index", "table": "t",
      "index": {"kind": "primary", "columns": ["b"]}}, {"op": "add_index", "table": "t",
      "index": {"name": "ix_a", "kind": "index", "key_parts": [{"column": "a", "length": 10, "order": "desc"}]}})j")));
  EXPECT_EQ("CREATE TABLE t (a TEXT, b INT, PRIMARY KEY (b), INDEX ix_a (a(10) DESC));\n", text(r2, ""));

  auto kind = [](const std::string &edit_json) {
    const auto x = edit(k_shop, {}, request("shop", edit_json));
    return std::holds_alternative<Edit_error>(x) ? std::get<Edit_error>(x).kind : "ok";
  };
  EXPECT_EQ("name-taken", kind(R"j({"op": "add_index", "table": "orders", "index": {"name": "IX_NOTE", "kind": "index", "columns": ["id"]}})j"));
  EXPECT_EQ("name-taken", kind(R"j({"op": "add_index", "table": "orders", "index": {"kind": "primary", "columns": ["note"]}})j"));
  EXPECT_EQ("unknown-object", kind(R"j({"op": "add_index", "table": "orders", "index": {"kind": "index", "columns": ["nope"]}})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "add_index", "table": "orders", "index": {"kind": "index"}})j"));
}

TEST(Schema_edit, drop_index_wherever_it_is_defined) {
  const std::string script =
      "CREATE TABLE t (a INT, b INT UNIQUE, c INT, KEY ix_a (a), KEY (c));\n"
      "ALTER TABLE t ADD INDEX ix_ab (a, b);\n"
      "ALTER TABLE t ADD COLUMN d INT, ADD INDEX ix_d (d);\n"
      "CREATE INDEX ix_c ON t (c);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_index", "table": "t", "name": "ix_a"},
      {"op": "drop_index", "table": "t", "name": "ix_ab"}, {"op": "drop_index", "table": "t", "name": "ix_d"},
      {"op": "drop_index", "table": "t", "name": "ix_c"}, {"op": "drop_index", "table": "t", "columns": ["b"]},
      {"op": "drop_index", "table": "t", "columns": ["c"]})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT, b INT, c INT);\n"
      "ALTER TABLE t ADD COLUMN d INT;\n",
      text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` DROP INDEX `ix_a`", "ALTER TABLE `t` DROP INDEX `ix_ab`",
                                      "ALTER TABLE `t` DROP INDEX `ix_d`", "ALTER TABLE `t` DROP INDEX `ix_c`"}),
            migration(r));
  // The unnamed ones have a name only the server knows.
  EXPECT_EQ((std::vector<std::string>{"no-migration", "no-migration"}), note_kinds(r));
  const Table *t = table(r, "", "t");
  ASSERT_NE(nullptr, t);
  EXPECT_TRUE(t->indexes.empty());
}

TEST(Schema_edit, drop_index_errors) {
  auto kind = [](const std::string &script, const std::string &edit_json) {
    const auto x = edit(script, {}, request("", edit_json));
    return std::holds_alternative<Edit_error>(x) ? std::get<Edit_error>(x).kind : "ok";
  };
  const std::string fk = "CREATE TABLE p (id INT PRIMARY KEY);\nCREATE TABLE c (pid INT, KEY ix (pid), FOREIGN KEY (pid) REFERENCES p (id));\n";
  // The foreign key needs the index, and the parent's key.
  EXPECT_EQ("referenced", kind(fk, R"j({"op": "drop_index", "table": "c", "name": "ix"})j"));
  EXPECT_EQ("referenced", kind(fk, R"j({"op": "drop_index", "table": "p", "kind": "primary"})j"));
  // Not when the key went first.
  EXPECT_EQ("ok", kind(fk, R"j({"op": "drop_foreign_key", "table": "c", "columns": ["pid"]}, {"op": "drop_index", "table": "c", "name": "ix"})j"));
  // An AUTO_INCREMENT column must lead an index.
  EXPECT_EQ("referenced", kind("CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY);\n",
                               R"j({"op": "drop_index", "table": "t", "kind": "primary"})j"));
  EXPECT_EQ("unknown-object", kind(fk, R"j({"op": "drop_index", "table": "c", "name": "nope"})j"));
  EXPECT_EQ("bad-request", kind(fk, R"j({"op": "drop_index", "table": "c", "name": "ix", "kind": "primary"})j"));
}

TEST(Schema_edit, set_primary_key) {
  // Written where the key is: its columns replaced.
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "set_primary_key", "table": "orders", "columns": ["id", "customer_id"]})j")));
  EXPECT_EQ(shop_with("  PRIMARY KEY (`id`),\n  INDEX", "  PRIMARY KEY (`id`, `customer_id`),\n  INDEX"), text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` DROP PRIMARY KEY, ADD PRIMARY KEY (`id`, `customer_id`)"},
            migration(r));
  // A column's PRIMARY KEY becomes an element; a table without one gets one.
  const auto r2 = ok(edit("CREATE TABLE t (a INT PRIMARY KEY, b INT);\nCREATE TABLE u (a INT, b INT);\n", {},
                          request("", R"j({"op": "set_primary_key", "table": "t", "columns": ["a", "b"]},
      {"op": "set_primary_key", "table": "u", "columns": ["b"]})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT, PRIMARY KEY (a, b));\nCREATE TABLE u (a INT, b INT, PRIMARY KEY (b));\n",
            text(r2, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` DROP PRIMARY KEY, ADD PRIMARY KEY (`a`, `b`)",
                                      "ALTER TABLE `u` ADD PRIMARY KEY (`b`)"}),
            migration(r2));
  // A key an ALTER TABLE adds is changed there.
  const auto r3 = ok(edit("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD PRIMARY KEY (a);\n", {},
                          request("", R"j({"op": "set_primary_key", "table": "t", "columns": ["b", "a"]})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD PRIMARY KEY (b, a);\n", text(r3, ""));
  // The same columns again change nothing.
  const auto r4 = ok(edit(k_shop, {}, request("shop", R"j({"op": "set_primary_key", "table": "orders", "columns": ["ID"]})j")));
  EXPECT_EQ(k_shop, text(r4, ""));
  EXPECT_TRUE(migration(r4).empty());
  EXPECT_EQ("unknown-object",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "set_primary_key", "table": "orders", "columns": ["nope"]})j"))).kind);
  // customer.id is AUTO_INCREMENT: it must lead an index.
  EXPECT_EQ("referenced",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "set_primary_key", "table": "customer", "columns": ["name"]})j"))).kind);
}

TEST(Schema_edit, add_foreign_key) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_foreign_key", "table": "orders",
      "foreign_key": {"name": "fk_2", "columns": ["id"], "references": {"table": "customer", "columns": ["id"]}, "on_delete": "NO ACTION"}})j")));
  EXPECT_EQ(shop_with("REFERENCES `customer` (`id`)\n)",
                      "REFERENCES `customer` (`id`),\n"
                      "  CONSTRAINT `fk_2` FOREIGN KEY (`id`) REFERENCES `customer` (`id`) ON DELETE NO ACTION\n)"),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` ADD CONSTRAINT `fk_2` FOREIGN KEY (`id`) REFERENCES `customer` (`id`) ON DELETE NO ACTION"},
            migration(r));
  // To a table the script creates later: an ALTER TABLE after both.
  const std::string script = "CREATE TABLE a (id INT PRIMARY KEY, b_id INT);\nCREATE TABLE b (id INT PRIMARY KEY);\nSELECT 1;\n";
  const auto r2 = ok(edit(script, {}, request("", R"j({"op": "add_foreign_key", "table": "a",
      "foreign_key": {"name": "fk_a_b", "columns": ["b_id"], "references": {"table": "b", "columns": ["id"]}}})j")));
  EXPECT_EQ("CREATE TABLE a (id INT PRIMARY KEY, b_id INT);\nCREATE TABLE b (id INT PRIMARY KEY);\n"
            "ALTER TABLE a ADD CONSTRAINT fk_a_b FOREIGN KEY (b_id) REFERENCES b (id);\nSELECT 1;\n",
            text(r2, ""));
  // After the ALTER TABLEs that add foreign keys already (a Workbench import).
  const auto r3 = ok(edit(script + "ALTER TABLE a ADD FOREIGN KEY (id) REFERENCES b (id);\nSELECT 2;\n", {},
                          request("", R"j({"op": "add_foreign_key", "table": "a",
      "foreign_key": {"name": "fk_a_b", "columns": ["b_id"], "references": {"table": "b", "columns": ["id"]}}})j")));
  EXPECT_NE(std::string::npos, text(r3, "").find("REFERENCES b (id);\nALTER TABLE a ADD CONSTRAINT fk_a_b"));
  EXPECT_EQ("unknown-object",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "add_foreign_key", "table": "orders",
      "foreign_key": {"columns": ["id"], "references": {"table": "nope", "columns": ["id"]}}})j"))).kind);
  EXPECT_EQ("name-taken",
            failed(edit(k_shop, {}, request("shop", R"j({"op": "add_foreign_key", "table": "orders",
      "foreign_key": {"name": "fk_orders_customer", "columns": ["id"], "references": {"table": "customer", "columns": ["id"]}}})j"))).kind);
}

TEST(Schema_edit, add_foreign_key_after_its_schemas_alter_tables_only) {
  // The ALTER TABLE of another schema's foreign key is after its USE, where
  // an unqualified ALTER TABLE a would name that schema's `a`; a DROP
  // FOREIGN KEY adds none.
  const std::string script =
      "USE s;\n"
      "CREATE TABLE a (id INT PRIMARY KEY, b_id INT);\n"
      "CREATE TABLE b (id INT PRIMARY KEY, CONSTRAINT fk_0 FOREIGN KEY (id) REFERENCES a (id));\n"
      "ALTER TABLE b ADD CONSTRAINT fk_b FOREIGN KEY (id) REFERENCES a (id);\n"
      "ALTER TABLE b DROP FOREIGN KEY fk_0;\n"
      "USE o;\n"
      "CREATE TABLE c (id INT PRIMARY KEY);\n"
      "CREATE TABLE d (c_id INT);\n"
      "ALTER TABLE d ADD FOREIGN KEY (c_id) REFERENCES c (id);\n";
  const auto r = ok(edit(script, {}, request("s", R"j({"op": "add_foreign_key", "table": "a",
      "foreign_key": {"name": "fk_a_b", "columns": ["b_id"], "references": {"table": "b", "columns": ["id"]}}})j")));
  EXPECT_EQ(shop_with_in(script, "ALTER TABLE b DROP",
                         "ALTER TABLE a ADD CONSTRAINT fk_a_b FOREIGN KEY (b_id) REFERENCES b (id);\nALTER TABLE b DROP"),
            text(r, ""));
}

TEST(Schema_edit, drop_foreign_key_wherever_it_is_defined) {
  const std::string script =
      "CREATE TABLE p (id INT PRIMARY KEY);\n"
      "CREATE TABLE c (a INT REFERENCES p (id), b INT, c INT,\n"
      "  CONSTRAINT fk_b FOREIGN KEY (b) REFERENCES p (id));\n"
      "ALTER TABLE c ADD CONSTRAINT fk_c FOREIGN KEY (c) REFERENCES p (id);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_foreign_key", "table": "c", "columns": ["a"]},
      {"op": "drop_foreign_key", "table": "c", "name": "fk_b"}, {"op": "drop_foreign_key", "table": "c", "name": "FK_C"})j")));
  EXPECT_EQ("CREATE TABLE p (id INT PRIMARY KEY);\nCREATE TABLE c (a INT, b INT, c INT);\n", text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `c` DROP FOREIGN KEY `fk_b`", "ALTER TABLE `c` DROP FOREIGN KEY `fk_c`"}),
            migration(r));
  EXPECT_EQ(std::vector<std::string>{"no-migration"}, note_kinds(r));
  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("", R"j({"op": "drop_foreign_key", "table": "c", "name": "nope"})j"))).kind);
}

TEST(Schema_edit, a_relationship_and_its_undo) {
  // The viewer's identifying 1:n relationship, one request, and its undo:
  // the inverse ops in reverse order give the script back.
  const auto r = ok(edit(k_shop, {}, request("shop", R"j(
      {"op": "add_column", "table": "orders", "column": {"name": "customer_id1", "type": "INT", "nullable": false}},
      {"op": "set_primary_key", "table": "orders", "columns": ["id", "customer_id1"]},
      {"op": "add_foreign_key", "table": "orders", "foreign_key": {"name": "fk_orders_customer1",
       "columns": ["customer_id1"], "references": {"table": "customer", "columns": ["id"]}}})j")));
  const Table *t = table(r, "shop", "orders");
  ASSERT_NE(nullptr, t);
  EXPECT_EQ(2u, t->foreign_keys.size());
  const auto undo = ok(edit(text(r, ""), {}, request("shop", R"j(
      {"op": "drop_foreign_key", "table": "orders", "name": "fk_orders_customer1"},
      {"op": "set_primary_key", "table": "orders", "columns": ["id"]},
      {"op": "drop_column", "table": "orders", "column": "customer_id1"})j")));
  EXPECT_EQ(k_shop, text(undo, ""));
  // A 1:1 relationship: a new column, its unique index, the key; undone in
  // reverse (the key first: the index serves it).
  const auto one = ok(edit(k_shop, {}, request("shop", R"j(
      {"op": "add_column", "table": "orders", "column": {"name": "customer_id1", "type": "INT", "nullable": false}},
      {"op": "add_index", "table": "orders", "index": {"name": "fk_1_UNIQUE", "kind": "unique", "columns": ["customer_id1"]}},
      {"op": "add_foreign_key", "table": "orders", "foreign_key": {"name": "fk_1",
       "columns": ["customer_id1"], "references": {"table": "customer", "columns": ["id"]}}})j")));
  EXPECT_EQ("referenced", failed(edit(text(one, ""), {}, request("shop", R"j(
      {"op": "drop_index", "table": "orders", "name": "fk_1_UNIQUE"})j"))).kind);
  const auto back = ok(edit(text(one, ""), {}, request("shop", R"j(
      {"op": "drop_foreign_key", "table": "orders", "name": "fk_1"},
      {"op": "drop_index", "table": "orders", "name": "fk_1_UNIQUE"},
      {"op": "drop_column", "table": "orders", "column": "customer_id1"})j")));
  EXPECT_EQ(k_shop, text(back, ""));
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// MSM scripts without `at`: new objects follow their neighbours

namespace mdbls {
namespace {

// An MSM script: tables in Section 140, a routine dropped and created and
// a view created or replaced in Section 150.
std::string msm_script(const std::string &section_150) {
  return "-- MSM Section 110: Database Schema Creation\n"
         "USE `shop`;\n"
         "\n"
         "-- #############################################################################\n"
         "-- MSM Section 140: Non-idempotent Schema Objects\n"
         "-- #############################################################################\n"
         "\n"
         "CREATE TABLE `customer` (\n  `id` INT NOT NULL,\n  PRIMARY KEY (`id`)\n);\n"
         "\n"
         "CREATE TABLE `orders` (\n  `id` INT NOT NULL,\n  `customer_id` INT NOT NULL,\n  PRIMARY KEY (`id`)\n);\n"
         "\n"
         "-- #############################################################################\n"
         "-- MSM Section 150: Idempotent Schema Objects\n"
         "-- #############################################################################\n" +
         section_150 +
         "\n"
         "-- #############################################################################\n"
         "-- MSM Section 170: Authorization\n"
         "-- #############################################################################\n"
         "\n"
         "SELECT 1;\n";
}

const std::string k_section_150 =
    "\n"
    "DELIMITER %%\n"
    "\n"
    "DROP PROCEDURE IF EXISTS `count_customers`%%\n"
    "CREATE PROCEDURE `count_customers`()\n"
    "BEGIN\n"
    "  SELECT COUNT(*) AS `customers` FROM `customer`;\n"
    "END%%\n"
    "\n"
    "CREATE OR REPLACE VIEW `customer_ids` AS\n"
    "    SELECT `id` FROM `customer`%%\n"
    "\n"
    "DELIMITER ;\n";

const char *const k_add_view = R"j({"op": "add_view", "view": {"name": "order_ids", "definition": "SELECT `id` FROM `orders`"}})j";
const char *const k_add_routine =
    R"j({"op": "add_routine", "routine": {"name": "count_orders", "kind": "procedure", "body": "BEGIN\n  SELECT COUNT(*) FROM `orders`;\nEND"}})j";

// `script` after `first`, then after `second` on the result.
std::string twice(const std::string &script, const std::string &first, const std::string &second) {
  const auto r = ok(edit(script, {}, request("shop", first)));
  return text(ok(edit(text(r, ""), {}, request("shop", second))), "");
}

}  // namespace

TEST(Schema_edit, msm_views_follow_a_view_created_or_replaced) {
  const auto r = ok(edit(msm_script(k_section_150), {}, request("shop", k_add_view)));
  EXPECT_EQ(msm_script(shop_with_in(k_section_150, "    SELECT `id` FROM `customer`%%\n",
                                    "    SELECT `id` FROM `customer`%%\n"
                                    "\n"
                                    "CREATE OR REPLACE VIEW `order_ids` AS SELECT `id` FROM `orders`%%\n")),
            text(r, ""));
  EXPECT_EQ(msm_script(k_section_150),
            twice(msm_script(k_section_150), k_add_view, R"j({"op": "drop_view", "view": "order_ids"})j"));
}

TEST(Schema_edit, a_view_after_a_dropped_and_replaced_view_is_not_dropped) {
  // CREATE OR REPLACE needs no DROP: the new view takes the OR REPLACE only.
  const auto r = ok(edit("DROP VIEW IF EXISTS v;\nCREATE OR REPLACE VIEW v AS SELECT 1;\n", {},
                         request("", R"j({"op": "add_view", "view": {"name": "w", "definition": "SELECT 2"}})j")));
  EXPECT_EQ("DROP VIEW IF EXISTS v;\nCREATE OR REPLACE VIEW v AS SELECT 1;\nCREATE OR REPLACE VIEW w AS SELECT 2;\n",
            text(r, ""));
}

TEST(Schema_edit, msm_routines_follow_a_routine_dropped_first) {
  const auto r = ok(edit(msm_script(k_section_150), {}, request("shop", k_add_routine)));
  // After the routine, with the blank line above its DROP.
  EXPECT_EQ(msm_script(shop_with_in(k_section_150, "END%%\n",
                                    "END%%\n"
                                    "\n"
                                    "DROP PROCEDURE IF EXISTS `count_orders`%%\n"
                                    "CREATE PROCEDURE `count_orders`()\n"
                                    "BEGIN\n"
                                    "  SELECT COUNT(*) FROM `orders`;\n"
                                    "END%%\n")),
            text(r, ""));
  // The migration has the CREATE: msm drops it and keeps the DROP of
  // Section 150.
  EXPECT_EQ(std::vector<std::string>{"CREATE PROCEDURE `count_orders`()\nBEGIN\n  SELECT COUNT(*) FROM `orders`;\nEND"},
            migration(r));
  // Dropped again, the DROP line goes too.
  EXPECT_EQ(msm_script(k_section_150),
            twice(msm_script(k_section_150), k_add_routine, R"j({"op": "drop_routine", "routine": "count_orders"})j"));
}

TEST(Schema_edit, msm_sections_do_not_place_objects) {
  // msm gives an MSM script's places (`at`); without one a first view
  // follows the last table, in Section 140, as in any script.
  const auto r = ok(edit(msm_script(""), {}, request("shop", k_add_view)));
  const std::string t = text(r, "");
  EXPECT_NE(std::string::npos, t.find("PRIMARY KEY (`id`)\n);\n\nCREATE VIEW `order_ids` AS SELECT `id` FROM `orders`;\n")) << t;
  EXPECT_EQ(msm_script(""), twice(msm_script(""), k_add_view, R"j({"op": "drop_view", "view": "order_ids"})j"));
}

TEST(Schema_edit, msm_tables_go_after_the_last_table) {
  const std::string script = msm_script(k_section_150);
  const auto r = ok(edit(script, {}, request("shop", R"j({"op": "add_table", "table": {"name": "product", "columns": [{"name": "id", "type": "INT"}]}})j")));
  const std::string t = text(r, "");
  EXPECT_LT(t.find("CREATE TABLE `product`"), t.find("MSM Section 150"));
  EXPECT_GT(t.find("CREATE TABLE `product`"), t.find("CREATE TABLE `orders`"));
}

TEST(Schema_edit, outside_msm_new_objects_follow_their_neighbours_form) {
  // A view after a view dropped first; a routine after one created or
  // replaced; a plain view after a plain one.
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "DROP VIEW IF EXISTS v;\n"
      "CREATE VIEW v AS SELECT a FROM t;\n"
      "CREATE OR REPLACE PROCEDURE p() SELECT 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_view", "view": {"name": "w", "definition": "SELECT 2"}},
      {"op": "add_routine", "routine": {"name": "q", "kind": "procedure", "body": "SELECT 2"}})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT);\n"
      "DROP VIEW IF EXISTS v;\n"
      "CREATE VIEW v AS SELECT a FROM t;\n"
      "DROP VIEW IF EXISTS w;\n"
      "CREATE VIEW w AS SELECT 2;\n"
      "CREATE OR REPLACE PROCEDURE p() SELECT 1;\n"
      "CREATE OR REPLACE PROCEDURE q() SELECT 2;\n",
      text(r, ""));
  const auto plain = ok(edit("CREATE VIEW v AS SELECT 1;\n", {}, request("", R"j({"op": "add_view", "view": {"name": "w", "definition": "SELECT 2"}})j")));
  EXPECT_EQ("CREATE VIEW v AS SELECT 1;\nCREATE VIEW w AS SELECT 2;\n", text(plain, ""));
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Migration tags and key names (msm reads the tags instead of the SQL)

namespace mdbls {
namespace {

Tags shop_tags(const std::string &edit_json) { return tags(ok(edit(k_shop, {}, request("shop", edit_json)))); }

}  // namespace

TEST(Schema_edit, migration_tags_of_objects) {
  EXPECT_EQ(Tags{"rename table customer -> client"}, shop_tags(rename_table("customer", "client")));
  EXPECT_EQ(Tags{"rename view v_orders -> v2"},
            shop_tags(R"j({"op": "rename_view", "view": "v_orders", "new_name": "v2"})j"));
  // No statement renames a routine: its DROP and its CREATE.
  EXPECT_EQ((Tags{"drop procedure p1", "create procedure p2"}),
            shop_tags(R"j({"op": "rename_routine", "routine": "p1", "new_name": "p2"})j"));
  EXPECT_EQ(Tags{"create table t2"},
            shop_tags(R"j({"op": "add_table", "table": {"name": "t2", "columns": [{"name": "a", "type": "INT"}]}})j"));
  EXPECT_EQ(Tags{"drop table orders"}, shop_tags(R"j({"op": "drop_table", "table": "orders"})j"));
  EXPECT_EQ(Tags{"create view v2"},
            shop_tags(R"j({"op": "add_view", "view": {"name": "v2", "definition": "SELECT 1"}})j"));
  EXPECT_EQ(Tags{"drop view v_orders"}, shop_tags(R"j({"op": "drop_view", "view": "v_orders"})j"));
  EXPECT_EQ(Tags{"create function f1"},
            shop_tags(R"j({"op": "add_routine", "routine": {"name": "f1", "kind": "function", "returns": "INT", "body": "RETURN 1"}})j"));
  EXPECT_EQ(Tags{"drop procedure p1"}, shop_tags(R"j({"op": "drop_routine", "routine": "p1"})j"));
}

TEST(Schema_edit, migration_tags_of_members) {
  EXPECT_EQ(Tags{"rename column note (orders) -> remark"},
            shop_tags(R"j({"op": "rename_column", "table": "orders", "column": "note", "new_name": "remark"})j"));
  EXPECT_EQ(Tags{"add column x (orders)"},
            shop_tags(R"j({"op": "add_column", "table": "orders", "column": {"name": "x", "type": "INT"}})j"));
  EXPECT_EQ(Tags{"drop column name (customer)"},
            shop_tags(R"j({"op": "drop_column", "table": "customer", "column": "name"})j"));
  // CHANGE COLUMN: renamed as it is altered.
  EXPECT_EQ(Tags{"alter column note (orders) -> remark"},
            shop_tags(R"j({"op": "modify_column", "table": "orders", "column": "note",
                "new_column": {"name": "remark", "type": "TEXT"}})j"));
  // The 1833 sequence: the foreign keys using the column go before it and
  // come back after.
  EXPECT_EQ((Tags{"drop foreign_key fk_orders_customer (orders)", "alter column id (customer)",
                  "add foreign_key fk_orders_customer (orders)"}),
            shop_tags(R"j({"op": "modify_column", "table": "customer", "column": "id",
                "new_column": {"name": "id", "type": "BIGINT", "nullable": false, "auto_increment": true}})j"));
  EXPECT_EQ(Tags{"alter table_options orders (orders)"},
            shop_tags(R"j({"op": "set_table_options", "table": "orders", "options": {"comment": "x"}})j"));
  EXPECT_EQ(Tags{"add index ix_x (orders)"},
            shop_tags(R"j({"op": "add_index", "table": "orders", "index": {"name": "ix_x", "kind": "index", "columns": ["note"]}})j"));
  EXPECT_EQ(Tags{"drop index ix_note (orders)"},
            shop_tags(R"j({"op": "drop_index", "table": "orders", "name": "ix_note"})j"));
  EXPECT_EQ(Tags{"drop primary_key PRIMARY (orders)"},
            shop_tags(R"j({"op": "drop_index", "table": "orders", "kind": "primary"})j"));
  EXPECT_EQ(Tags{"alter primary_key PRIMARY (orders)"},
            shop_tags(R"j({"op": "set_primary_key", "table": "orders", "columns": ["id", "customer_id"]})j"));
  EXPECT_EQ(Tags{"add primary_key PRIMARY (t)"},
            tags(ok(edit("CREATE TABLE t (a INT);\n", {}, request("", R"j({"op": "set_primary_key", "table": "t", "columns": ["a"]})j")))));
  EXPECT_EQ(Tags{"add foreign_key fk_x (orders)"},
            shop_tags(R"j({"op": "add_foreign_key", "table": "orders",
                "foreign_key": {"name": "fk_x", "columns": ["id"], "references": {"table": "customer", "columns": ["id"]}}})j"));
  EXPECT_EQ(Tags{"drop foreign_key fk_orders_customer (orders)"},
            shop_tags(R"j({"op": "drop_foreign_key", "table": "orders", "name": "fk_orders_customer"})j"));
}

TEST(Schema_edit, migration_tags_in_the_json) {
  const auto r = ok(edit(k_shop, {}, request("shop", R"j({"op": "rename_column", "table": "orders", "column": "note", "new_name": "remark"},
      {"op": "drop_view", "view": "v_orders"})j")));
  rapidjson::Document d;
  d.Parse(edit_result_json(r, "-", k_dir).c_str());
  ASSERT_TRUE(d.IsObject());
  const auto &m = d["migration"];
  ASSERT_EQ(2u, m.Size());
  EXPECT_STREQ("rename", m[0]["action"].GetString());
  EXPECT_STREQ("column", m[0]["object"].GetString());
  EXPECT_STREQ("note", m[0]["name"].GetString());
  EXPECT_STREQ("orders", m[0]["table"].GetString());
  EXPECT_STREQ("remark", m[0]["new_name"].GetString());
  // An object: no table, no new name.
  EXPECT_STREQ("drop", m[1]["action"].GetString());
  EXPECT_STREQ("view", m[1]["object"].GetString());
  EXPECT_FALSE(m[1].HasMember("table"));
  EXPECT_FALSE(m[1].HasMember("new_name"));
}

// Every key gets a name when it is created, so a later drop can name it.
TEST(Schema_edit, new_keys_are_named) {
  // An index: its first column's name, as the server would give it.
  const auto ix = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_index", "table": "orders", "index": {"kind": "index", "columns": ["customer_id"]}},
      {"op": "add_index", "table": "orders", "index": {"kind": "unique", "columns": ["customer_id", "id"]}})j")));
  EXPECT_EQ((Tags{"add index customer_id (orders)", "add index customer_id_2 (orders)"}), tags(ix));
  EXPECT_NE(std::string::npos, text(ix, "").find("INDEX `customer_id` (`customer_id`)")) << text(ix, "");
  // An unnamed index already there has the server's name: a column's UNIQUE.
  EXPECT_EQ(Tags{"add index b_2 (t)"},
            tags(ok(edit("CREATE TABLE t (a INT, b INT UNIQUE);\n", {},
                         request("", R"j({"op": "add_index", "table": "t", "index": {"kind": "index", "columns": ["b"]}})j")))));
  // A foreign key: fk_<table>_<referenced table>, unique in the schema.
  const auto fk = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_foreign_key", "table": "orders",
      "foreign_key": {"columns": ["id"], "references": {"table": "customer", "columns": ["id"]}}})j")));
  EXPECT_EQ(Tags{"add foreign_key fk_orders_customer_2 (orders)"}, tags(fk));
  // A new table's keys.
  const auto t = ok(edit(k_shop, {}, request("shop", R"j({"op": "add_table", "table": {"name": "item",
      "columns": [{"name": "id", "type": "INT"}, {"name": "order_id", "type": "INT"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}, {"kind": "index", "columns": ["order_id"]}],
      "foreign_keys": [{"columns": ["order_id"], "references": {"table": "orders", "columns": ["id"]}}]}})j")));
  const auto *item = table(t, "shop", "item");
  ASSERT_NE(nullptr, item);
  ASSERT_EQ(2u, item->indexes.size());
  EXPECT_EQ("order_id", item->indexes[1].name);
  ASSERT_EQ(1u, item->foreign_keys.size());
  EXPECT_EQ("fk_item_orders", item->foreign_keys[0].name);
  // A name past 64 characters is cut to leave room for the suffix.
  const std::string long_table(60, 't');
  const std::string first = ("fk_" + long_table + "_u").substr(0, 64);  // taken
  const auto cut = ok(edit("CREATE TABLE u (id INT PRIMARY KEY);\nCREATE TABLE " + long_table + " (u_id INT, CONSTRAINT `" +
                               first + "` FOREIGN KEY (u_id) REFERENCES u (id));\n",
                           {}, request("", R"j({"op": "add_foreign_key", "table": ")j" + long_table + R"j(",
      "foreign_key": {"columns": ["u_id"], "references": {"table": "u", "columns": ["id"]}}})j")));
  ASSERT_EQ(1u, cut.migration.size());
  EXPECT_EQ("fk_" + long_table.substr(0, 59) + "_2", cut.migration[0].name);
}

TEST(Schema_edit, ops_json) {
  rapidjson::Document d;
  d.Parse(edit_ops_json().c_str());
  ASSERT_TRUE(d.IsObject());
  EXPECT_EQ(1, d["format"].GetInt());
  std::string ops;
  for (const auto &o : d["ops"].GetArray()) ops += (ops.empty() ? "" : " ") + std::string(o.GetString());
  EXPECT_EQ(supported_edit_ops(), ops);
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Triggers and events

namespace mdbls {
namespace {

const char *const k_add_trigger =
    R"j({"op": "add_trigger", "trigger": {"name": "orders_bi", "timing": "BEFORE", "events": "INSERT", "table": "orders", "body": "BEGIN\n  SET NEW.note = 'new';\nEND"}})j";
const char *const k_add_event =
    R"j({"op": "add_event", "event": {"name": "purge", "schedule": "EVERY 1 DAY", "body": "DELETE FROM `orders`"}})j";

}  // namespace

TEST(Schema_edit, trigger_and_event_request_errors) {
  auto kind = [](const std::string &edit_json) {
    const auto r = parse_edit_request(request("s", edit_json));
    if (const auto *e = std::get_if<Edit_error>(&r)) return e->kind + ": " + e->message;
    return std::string("ok");
  };
  EXPECT_EQ("ok", kind(k_add_trigger));
  // The outline's shape: events is a string.
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": ["INSERT"], "table": "x", "body": "SET @a = 1"}})j"));
  EXPECT_EQ("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "after", "events": "update  or delete", "table": "x", "body": "SET @a = 1", "update_columns": ["a"], "order": null, "definer": null}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "INSERT OR INSERT", "table": "x", "body": "SET @a = 1"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "TRUNCATE", "table": "x", "body": "SET @a = 1"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "DURING", "events": "INSERT", "table": "x", "body": "SET @a = 1"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "INSERT", "table": "x", "body": "SET @a = 1", "update_columns": ["a"]}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "INSERT", "table": "x", "body": " "}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "INSERT", "table": "x", "body": "SET @a = 1", "order": {"kind": "AFTER", "trigger": "u"}}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_trigger", "trigger": {"name": "t", "timing": "BEFORE", "events": "INSERT", "body": "SET @a = 1"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "drop_trigger", "trigger": "t", "kind": "x"})j"));
  EXPECT_EQ("ok", kind(k_add_event));
  EXPECT_EQ("ok", kind(R"j({"op": "add_event", "event": {"name": "e", "schedule": "AT CURRENT_TIMESTAMP", "body": "SELECT 1", "status": "disable on slave", "comment": "c", "on_completion_preserve": false, "definer": null}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_event", "event": {"name": "e", "body": "SELECT 1"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "add_event", "event": {"name": "e", "schedule": "EVERY 1 DAY", "body": "SELECT 1", "status": "ON"}})j"));
  EXPECT_NE("ok", kind(R"j({"op": "rename_event", "event": "e"})j"));
  EXPECT_EQ("bad-request: the name `" + std::string(65, 'x') + "` is longer than 64 characters",
            kind(R"j({"op": "rename_trigger", "trigger": "t", "new_name": ")j" + std::string(65, 'x') + "\"}"));
}

TEST(Schema_edit, add_trigger) {
  const auto r = ok(edit(k_shop, {}, request("shop", k_add_trigger)));
  // After the last routine, in its DELIMITER block.
  EXPECT_EQ(shop_with("END$$\n", "END$$\n"
                                 "CREATE TRIGGER `orders_bi` BEFORE INSERT ON `orders` FOR EACH ROW\n"
                                 "BEGIN\n"
                                 "  SET NEW.note = 'new';\n"
                                 "END$$\n"),
            text(r, ""));
  EXPECT_EQ(Tags{"create trigger orders_bi"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"CREATE TRIGGER `orders_bi` BEFORE INSERT ON `orders` FOR EACH ROW\nBEGIN\n  SET NEW.note = 'new';\nEND"},
            migration(r));
  EXPECT_EQ(std::vector<std::string>{"trigger-created"}, note_kinds(r));
  const Schema *s = r.outline.catalog.find("shop");
  ASSERT_NE(nullptr, s);
  ASSERT_EQ(1u, s->triggers.size());
  EXPECT_EQ("INSERT", s->triggers[0].events);
  // Dropped again, the script is as it was.
  EXPECT_EQ(k_shop, twice(k_shop, k_add_trigger, R"j({"op": "drop_trigger", "trigger": "orders_bi", "table": "orders"})j"));

  auto refused = [](const std::string &edit_json) { return failed(edit(k_shop, {}, request("shop", edit_json))).kind; };
  EXPECT_EQ("unknown-object", refused(R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "INSERT", "table": "v_orders", "body": "SET @a = 1"}})j"));
  EXPECT_EQ("unknown-object", refused(R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "INSERT", "table": "nope", "body": "SET @a = 1"}})j"));
  EXPECT_EQ("unknown-object", refused(R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "INSERT", "table": "orders", "body": "SET @a = 1", "order": {"kind": "FOLLOWS", "trigger": "nope"}}})j"));
  EXPECT_EQ("bad-request", refused(R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "INSERT", "table": "orders", "body": "BEGIN SET FROM; END"}})j"));
  EXPECT_EQ("name-taken", failed(edit(k_shop, {}, request("shop", std::string(k_add_trigger) + ", " + k_add_trigger))).kind);
}

TEST(Schema_edit, add_trigger_with_all_its_members) {
  const std::string script = "CREATE TABLE t (a INT, b INT);\nCREATE TRIGGER t1 BEFORE INSERT OR UPDATE ON t FOR EACH ROW SET NEW.a = 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_trigger", "trigger": {"name": "t2", "timing": "before", "events": "update or insert", "table": "T", "update_columns": ["b"], "order": {"kind": "follows", "trigger": "T1"}, "definer": "`root`@`localhost`", "body": "SET NEW.b = 2"}})j")));
  // After the last trigger; names as the request's objects spell them.
  EXPECT_EQ(script +
                "CREATE DEFINER=`root`@`localhost` TRIGGER t2 BEFORE UPDATE OR INSERT OF b ON t FOR EACH ROW FOLLOWS t1\n"
                "  SET NEW.b = 2;\n",
            text(r, ""));
  const Schema *s = r.outline.catalog.find("");
  ASSERT_NE(nullptr, s);
  ASSERT_EQ(2u, s->triggers.size());
  const Trigger &t = s->triggers[1];
  EXPECT_EQ("UPDATE OR INSERT", t.events);
  EXPECT_EQ(std::vector<std::string>{"b"}, t.update_columns);
  EXPECT_EQ("FOLLOWS", t.order_kind);
  EXPECT_EQ("t1", t.order_trigger);
  EXPECT_EQ("t", t.table);
}

TEST(Schema_edit, add_trigger_update_columns_are_the_tables) {
  const std::string script = "CREATE TABLE t (a INT, b INT);\n";
  EXPECT_EQ("unknown-object",
            failed(edit(script, {}, request("", R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "UPDATE", "table": "t", "update_columns": ["c"], "body": "SET NEW.a = 1"}})j"))).kind);
  // Spelled as the table spells them.
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "UPDATE", "table": "t", "update_columns": ["B"], "body": "SET NEW.a = 1"}})j")));
  EXPECT_EQ(script + "CREATE TRIGGER x BEFORE UPDATE OF b ON t FOR EACH ROW SET NEW.a = 1;\n", text(r, ""));
}

TEST(Schema_edit, a_trigger_goes_after_its_table) {
  // Routines first, tables after them: the trigger goes after its table.
  const std::string script = "CREATE PROCEDURE p() SELECT 1;\nCREATE TABLE t (a INT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": "BEFORE", "events": "INSERT", "table": "t", "body": "SET NEW.a = 1"}})j")));
  EXPECT_EQ(script + "CREATE TRIGGER x BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n", text(r, ""));
}

TEST(Schema_edit, drop_trigger) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "\n"
      "DROP TRIGGER IF EXISTS t1;\n"
      "CREATE TRIGGER t1 BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW FOLLOWS t1 SET NEW.a = 2;\n";
  // t2 follows t1: its CREATE fails without t1.
  EXPECT_EQ("referenced", failed(edit(script, {}, request("", R"j({"op": "drop_trigger", "trigger": "t1"})j"))).kind);
  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("", R"j({"op": "drop_trigger", "trigger": "t2", "table": "u"})j"))).kind);
  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("", R"j({"op": "drop_trigger", "trigger": "t3"})j"))).kind);
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_trigger", "trigger": "t2"}, {"op": "drop_trigger", "trigger": "T1", "table": "T"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\n", text(r, ""));
  EXPECT_EQ((Tags{"drop trigger t2", "drop trigger t1"}), tags(r));
  EXPECT_EQ((std::vector<std::string>{"DROP TRIGGER `t2`", "DROP TRIGGER `t1`"}), migration(r));
}

TEST(Schema_edit, rename_trigger) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "DELIMITER ;;\n"
      "DROP TRIGGER IF EXISTS `t1`;;\n"
      "/*!50003 CREATE*/ /*!50017 DEFINER=`root`@`localhost`*/ /*!50003 TRIGGER `t1` BEFORE INSERT ON `t` FOR EACH ROW BEGIN\n"
      "  SET @msg = 't1';\n"
      "END */;;\n"
      "CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW PRECEDES `t1` SET NEW.a = 2;;\n"
      "DELIMITER ;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_trigger", "trigger": "t1", "new_name": "t one"})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT);\n"
      "DELIMITER ;;\n"
      "DROP TRIGGER IF EXISTS `t one`;;\n"
      "/*!50003 CREATE*/ /*!50017 DEFINER=`root`@`localhost`*/ /*!50003 TRIGGER `t one` BEFORE INSERT ON `t` FOR EACH ROW BEGIN\n"
      "  SET @msg = 't1';\n"
      "END */;;\n"
      "CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW PRECEDES `t one` SET NEW.a = 2;;\n"
      "DELIMITER ;\n",
      text(r, ""));
  // t2 fires after the trigger created again unless it is created again
  // after it too.
  EXPECT_EQ((Tags{"drop trigger t1", "drop trigger t2", "create trigger t one", "create trigger t2"}), tags(r));
  ASSERT_EQ(4u, migration(r).size());
  EXPECT_EQ("DROP TRIGGER `t1`", migration(r)[0]);
  EXPECT_EQ(0u, migration(r)[2].find("/*!50003 CREATE*/"));
  EXPECT_EQ("CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW PRECEDES `t one` SET NEW.a = 2", migration(r)[3]);
  EXPECT_EQ((std::vector<std::string>{"name-in-string", "trigger-recreated", "trigger-recreated"}), note_kinds(r));
  EXPECT_EQ("name-taken", failed(edit(script, {}, request("", R"j({"op": "rename_trigger", "trigger": "t1", "new_name": "T2"})j"))).kind);
  // The same name again changes nothing to migrate.
  EXPECT_EQ(Tags{}, tags(ok(edit(script, {}, request("", R"j({"op": "rename_trigger", "trigger": "t1", "new_name": "t1"})j")))));
}

TEST(Schema_edit, a_renamed_trigger_keeps_its_place_in_the_firing_order) {
  // MariaDB orders a table's triggers of one timing and event by when they
  // were created: those created after the renamed one, on an event it (or
  // one of them) fires on, are created again after it.
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE TRIGGER a BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE TRIGGER other_timing AFTER INSERT ON t FOR EACH ROW SET @x = 1;\n"
      "CREATE TRIGGER other_event BEFORE DELETE ON t FOR EACH ROW SET @x = 2;\n"
      "CREATE TRIGGER b BEFORE INSERT OR UPDATE ON t FOR EACH ROW SET @x = 3;\n"
      "CREATE TRIGGER c BEFORE UPDATE ON t FOR EACH ROW FOLLOWS b SET @x = 4;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_trigger", "trigger": "a", "new_name": "a2"})j")));
  EXPECT_EQ((Tags{"drop trigger a", "drop trigger b", "drop trigger c", "create trigger a2", "create trigger b",
                  "create trigger c"}),
            tags(r));
}

TEST(Schema_edit, a_trigger_follows_one_of_its_timing_and_events) {
  // MariaDB error 4031 otherwise.
  const std::string script = "CREATE TABLE t (a INT);\nCREATE TRIGGER m BEFORE UPDATE OR DELETE ON t FOR EACH ROW SET @x = 1;\n";
  auto follows_m = [&](const std::string &timing, const std::string &events) {
    const auto r = edit(script, {}, request("", R"j({"op": "add_trigger", "trigger": {"name": "x", "timing": ")j" + timing +
                                                    R"j(", "events": ")j" + events +
                                                    R"j(", "table": "t", "body": "SET @y = 1", "order": {"kind": "FOLLOWS", "trigger": "m"}}})j"));
    return std::holds_alternative<Edit_result>(r) ? std::string("ok") : std::get<Edit_error>(r).kind;
  };
  EXPECT_EQ("ok", follows_m("BEFORE", "UPDATE"));
  EXPECT_EQ("ok", follows_m("BEFORE", "DELETE OR UPDATE"));
  EXPECT_EQ("unknown-object", follows_m("AFTER", "UPDATE"));
  EXPECT_EQ("unknown-object", follows_m("BEFORE", "INSERT"));
  EXPECT_EQ("unknown-object", follows_m("BEFORE", "INSERT OR DELETE"));
  EXPECT_EQ("unknown-object", follows_m("BEFORE", "UPDATE OR DELETE OR INSERT"));
}

TEST(Schema_edit, add_drop_and_rename_event) {
  const auto r = ok(edit(k_shop, {}, request("shop", k_add_event)));
  EXPECT_EQ(shop_with("END$$\n", "END$$\nCREATE EVENT `purge` ON SCHEDULE EVERY 1 DAY DO DELETE FROM `orders`$$\n"), text(r, ""));
  EXPECT_EQ(Tags{"create event purge"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"event-created"}, note_kinds(r));
  EXPECT_EQ(k_shop, twice(k_shop, k_add_event, R"j({"op": "drop_event", "event": "purge"})j"));
  EXPECT_EQ("name-taken", failed(edit(k_shop, {}, request("shop", std::string(k_add_event) + ", " + k_add_event))).kind);
  EXPECT_EQ("bad-request", failed(edit(k_shop, {}, request("shop", R"j({"op": "add_event", "event": {"name": "e", "schedule": "EVERY DAY", "body": "SELECT 1"}})j"))).kind);

  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "DROP EVENT IF EXISTS e1;\n"
      "CREATE EVENT e1 ON SCHEDULE EVERY 1 DAY DO DELETE FROM t;\n"
      "ALTER EVENT e1 DISABLE;\n";
  const auto rn = ok(edit(script, {}, request("", R"j({"op": "rename_event", "event": "E1", "new_name": "e2"})j")));
  EXPECT_EQ(
      "CREATE TABLE t (a INT);\n"
      "DROP EVENT IF EXISTS e2;\n"
      "CREATE EVENT e2 ON SCHEDULE EVERY 1 DAY DO DELETE FROM t;\n"
      "ALTER EVENT e2 DISABLE;\n",
      text(rn, ""));
  EXPECT_EQ(Tags{"rename event e1 -> e2"}, tags(rn));
  EXPECT_EQ(std::vector<std::string>{"ALTER EVENT `e1` RENAME TO `e2`"}, migration(rn));
  // A change of case is no rename on the server.
  EXPECT_EQ(Tags{}, tags(ok(edit(script, {}, request("", R"j({"op": "rename_event", "event": "e1", "new_name": "E1"})j")))));
  const auto d = ok(edit(script, {}, request("", R"j({"op": "drop_event", "event": "e1"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\n", text(d, ""));
  EXPECT_EQ(Tags{"drop event e1"}, tags(d));
  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("", R"j({"op": "drop_event", "event": "e9"})j"))).kind);
}

TEST(Schema_edit, rename_table_keeps_its_triggers) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE TRIGGER t1 BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE EVENT e1 ON SCHEDULE EVERY 1 DAY DO DELETE FROM t;\n";
  const auto r = ok(edit(script, {}, request("", rename_table("t", "u"))));
  EXPECT_EQ(
      "CREATE TABLE u (a INT);\n"
      "CREATE TRIGGER t1 BEFORE INSERT ON u FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE EVENT e1 ON SCHEDULE EVERY 1 DAY DO DELETE FROM u;\n",
      text(r, ""));
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Sequences

namespace mdbls {
namespace {

const char *const k_add_sequence = R"j({"op": "add_sequence", "sequence": {"name": "order_ids"}})j";

const std::string k_sequences =
    "CREATE DATABASE shop;\n"
    "USE shop;\n"
    "\n"
    "CREATE SEQUENCE `s` START WITH 100;\n"
    "ALTER SEQUENCE `s` RESTART 100;\n"
    "CREATE TABLE `t` (`id` INT DEFAULT NEXT VALUE FOR `s`, `b` INT);\n"
    "CREATE TABLE `u` (`a` INT);\n"
    "CREATE VIEW `v` AS SELECT NEXTVAL(`s`) AS `n`;\n";

}  // namespace

TEST(Schema_edit, sequence_request_errors) {
  auto kind = [](const std::string &edit_json) {
    const auto r = parse_edit_request(request("s", edit_json));
    return std::holds_alternative<Edit_request>(r) ? std::string("ok") : std::get<Edit_error>(r).kind;
  };
  EXPECT_EQ("ok", kind(k_add_sequence));
  EXPECT_EQ("ok", kind(R"j({"op": "add_sequence", "sequence": {"name": "q", "type": "INT UNSIGNED", "start": "1", "increment": "-1", "minvalue": null, "maxvalue": "100", "cache": "0", "cycle": true, "options": {"engine": "InnoDB"}}})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "add_sequence", "sequence": {"name": "q", "start": "one"}})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "add_sequence", "sequence": {"name": "q", "start": 1}})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "add_sequence", "sequence": {"name": "q", "order": "x"}})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "drop_sequence", "sequence": "q", "table": "t"})j"));
  EXPECT_EQ("bad-request", kind(R"j({"op": "rename_sequence", "sequence": "q"})j"));
}

TEST(Schema_edit, add_sequence) {
  // After the last sequence.
  const auto r = ok(edit(k_sequences, {}, request("shop", R"j({"op": "add_sequence", "sequence": {"name": "q", "start": "1", "increment": "2", "cache": "0", "cycle": false}})j")));
  EXPECT_EQ(shop_with_in(k_sequences, "CREATE SEQUENCE `s` START WITH 100;\n",
                         "CREATE SEQUENCE `s` START WITH 100;\n\nCREATE SEQUENCE `q` START WITH 1 INCREMENT BY 2 NOCACHE NOCYCLE;\n"),
            text(r, ""));
  EXPECT_EQ(Tags{"create sequence q"}, tags(r));
  EXPECT_TRUE(note_kinds(r).empty());
  // Without one, before the first table, whose defaults may use it.
  const auto f = ok(edit(k_shop, {}, request("shop", k_add_sequence)));
  EXPECT_EQ(shop_with("USE shop;\n", "USE shop;\nCREATE SEQUENCE `order_ids`;\n"), text(f, ""));
  EXPECT_EQ(k_shop, twice(k_shop, k_add_sequence, R"j({"op": "drop_sequence", "sequence": "order_ids"})j"));
  // One namespace with tables and views.
  EXPECT_EQ("name-taken", failed(edit(k_shop, {}, request("shop", R"j({"op": "add_sequence", "sequence": {"name": "orders"}})j"))).kind);
  EXPECT_EQ("name-taken", failed(edit(k_sequences, {}, request("shop", R"j({"op": "add_view", "view": {"name": "s", "definition": "SELECT 1"}})j"))).kind);
  EXPECT_EQ("name-taken", failed(edit(k_sequences, {}, request("shop", rename_table("u", "S")))).kind);
}

TEST(Schema_edit, drop_sequence) {
  // A column default takes values from it: the CREATE TABLE would fail.
  EXPECT_EQ("referenced", failed(edit(k_sequences, {}, request("shop", R"j({"op": "drop_sequence", "sequence": "s"})j"))).kind);
  EXPECT_EQ("unknown-object", failed(edit(k_sequences, {}, request("shop", R"j({"op": "drop_sequence", "sequence": "t"})j"))).kind);
  const std::string script =
      "CREATE SEQUENCE s;\n"
      "ALTER SEQUENCE s RESTART 1;\n"
      "CREATE TABLE t (a INT);\n"
      "CREATE VIEW v AS SELECT NEXTVAL(s) AS n;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "drop_sequence", "sequence": "s"})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nCREATE VIEW v AS SELECT NEXTVAL(s) AS n;\n", text(r, ""));
  EXPECT_EQ(Tags{"drop sequence s"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"DROP SEQUENCE `s`"}, migration(r));
  EXPECT_EQ(std::vector<std::string>{"still-referenced"}, note_kinds(r));
}

TEST(Schema_edit, a_sequence_goes_above_the_first_tables_banner) {
  // Nothing above the first table but its banner: the sequence goes above
  // the banner, not between it and its table.
  const std::string script =
      "-- Table t\n"
      "CREATE TABLE t (a INT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_sequence", "sequence": {"name": "q"}})j")));
  const std::string got = text(r, "");
  EXPECT_EQ("CREATE SEQUENCE `q`;\n\n" + script, got);
  EXPECT_EQ(script, twice(script, R"j({"op": "add_sequence", "sequence": {"name": "q"}})j",
                          R"j({"op": "drop_sequence", "sequence": "q"})j"));
}

TEST(Schema_edit, a_sequence_goes_above_the_first_table_with_nothing_of_its_kind) {
  // No sequence to follow: the end of what is above the first table, or
  // the script's start, or below its opening comments.
  const char *const add = R"j({"op": "add_sequence", "sequence": {"name": "q"}})j";
  const char *const drop = R"j({"op": "drop_sequence", "sequence": "q"})j";
  auto added = [&](const std::string &script) {
    EXPECT_EQ(script, twice(script, add, drop)) << script;
    return text(ok(edit(script, {}, request("", add))), "");
  };
  EXPECT_EQ("CREATE SEQUENCE `q`;\n\nCREATE TABLE t (a INT);\n", added("CREATE TABLE t (a INT);\n"));
  EXPECT_EQ("-- Script header\n\nCREATE SEQUENCE `q`;\n\nCREATE TABLE t (a INT);\n",
            added("-- Script header\n\nCREATE TABLE t (a INT);\n"));
  // Above the table's DROP ... IF EXISTS, after the statement above it.
  EXPECT_EQ("SET NAMES utf8mb4;\nCREATE SEQUENCE `q`;\n\nDROP TABLE IF EXISTS t;\nCREATE TABLE t (a INT);\n",
            added("SET NAMES utf8mb4;\n\nDROP TABLE IF EXISTS t;\nCREATE TABLE t (a INT);\n"));
  // The statement above ends a DELIMITER block: in it, with its delimiter.
  EXPECT_EQ("DELIMITER $$\nCREATE PROCEDURE p() BEGIN SELECT 1; END$$\nCREATE SEQUENCE `q`$$\nDELIMITER ;\n\n"
            "CREATE TABLE t (a INT);\n",
            added("DELIMITER $$\nCREATE PROCEDURE p() BEGIN SELECT 1; END$$\nDELIMITER ;\n\nCREATE TABLE t (a INT);\n"));
}

TEST(Schema_edit, a_sequence_set_as_a_default_by_alter_table) {
  // ALTER COLUMN ... SET DEFAULT: the deployed default names it too.
  const std::string script =
      "CREATE SEQUENCE s;\n"
      "CREATE TABLE t (id INT, b INT);\n"
      "ALTER TABLE t ALTER COLUMN id SET DEFAULT NEXT VALUE FOR s;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "ids"})j")));
  EXPECT_EQ((Tags{"rename sequence s -> ids", "alter column id (t)"}), tags(r));
  EXPECT_EQ("ALTER TABLE `t` ALTER COLUMN `id` SET DEFAULT NEXT VALUE FOR ids", migration(r).back());
  EXPECT_EQ("referenced", failed(edit(script, {}, request("", R"j({"op": "drop_sequence", "sequence": "s"})j"))).kind);
  // A default changed by a later MODIFY: the CREATE TABLE still names it,
  // and fails without it.
  const std::string modified =
      "CREATE SEQUENCE s;\n"
      "CREATE TABLE t (id INT DEFAULT NEXT VALUE FOR s);\n"
      "ALTER TABLE t MODIFY id INT DEFAULT 0;\n";
  EXPECT_EQ("referenced", failed(edit(modified, {}, request("", R"j({"op": "drop_sequence", "sequence": "s"})j"))).kind);
  EXPECT_EQ(Tags{"rename sequence s -> ids"},
            tags(ok(edit(modified, {}, request("", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "ids"})j")))));
  // A default a later ALTER COLUMN sets to a constant is not set again.
  const std::string reset =
      "CREATE SEQUENCE s;\n"
      "CREATE TABLE t (id INT DEFAULT NEXT VALUE FOR s);\n"
      "ALTER TABLE t ALTER COLUMN id SET DEFAULT 0;\n";
  EXPECT_EQ(Tags{"rename sequence s -> ids"},
            tags(ok(edit(reset, {}, request("", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "ids"})j")))));
  // An ALTER TABLE of the sequence itself does not keep it from being dropped.
  const std::string altered =
      "CREATE SEQUENCE s;\n"
      "ALTER TABLE s COMMENT 'ids';\n"
      "CREATE TABLE t (id INT);\n";
  EXPECT_EQ(Tags{"drop sequence s"},
            tags(ok(edit(altered, {}, request("", R"j({"op": "drop_sequence", "sequence": "s"})j")))));
}

TEST(Schema_edit, a_sequence_is_used_where_the_resolver_finds_it) {
  // Not by its words: `value` is no reference in NEXT VALUE FOR `other`, nor
  // `s` in a string.
  const std::string script =
      "CREATE SEQUENCE `value`;\n"
      "CREATE SEQUENCE `other`;\n"
      "CREATE SEQUENCE s;\n"
      "CREATE TABLE t (a INT DEFAULT NEXT VALUE FOR `other`, b TEXT DEFAULT 'next s');\n";
  const auto d = ok(edit(script, {}, request("", R"j({"op": "drop_sequence", "sequence": "value"}, {"op": "drop_sequence", "sequence": "s"})j")));
  EXPECT_EQ((Tags{"drop sequence value", "drop sequence s"}), tags(d));
  EXPECT_EQ("referenced", failed(edit(script, {}, request("", R"j({"op": "drop_sequence", "sequence": "other"})j"))).kind);
  const auto r = ok(edit(script, {}, request("", R"j({"op": "rename_sequence", "sequence": "value", "new_name": "v2"})j")));
  EXPECT_EQ(Tags{"rename sequence value -> v2"}, tags(r));
}

TEST(Schema_edit, rename_sequence) {
  const auto r = ok(edit(k_sequences, {}, request("shop", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "ids"})j")));
  EXPECT_EQ(
      "CREATE DATABASE shop;\n"
      "USE shop;\n"
      "\n"
      "CREATE SEQUENCE `ids` START WITH 100;\n"
      "ALTER SEQUENCE `ids` RESTART 100;\n"
      "CREATE TABLE `t` (`id` INT DEFAULT NEXT VALUE FOR `ids`, `b` INT);\n"
      "CREATE TABLE `u` (`a` INT);\n"
      "CREATE VIEW `v` AS SELECT NEXTVAL(`ids`) AS `n`;\n",
      text(r, ""));
  // A deployed column default still names the old sequence after RENAME
  // TABLE: it is set again.
  EXPECT_EQ((Tags{"rename sequence s -> ids", "alter column id (t)"}), tags(r));
  EXPECT_EQ((std::vector<std::string>{"RENAME TABLE `s` TO `ids`",
                                      "ALTER TABLE `t` ALTER COLUMN `id` SET DEFAULT NEXT VALUE FOR `ids`"}),
            migration(r));
  EXPECT_EQ("name-taken", failed(edit(k_sequences, {}, request("shop", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "v"})j"))).kind);
  EXPECT_EQ("unknown-object", failed(edit(k_sequences, {}, request("shop", R"j({"op": "rename_sequence", "sequence": "u", "new_name": "x"})j"))).kind);
  // And back.
  EXPECT_EQ(k_sequences, text(ok(edit(text(r, ""), {}, request("shop", R"j({"op": "rename_sequence", "sequence": "ids", "new_name": "s"})j"))), ""));
  // A default a later ALTER TABLE drops is not set again.
  const auto d = ok(edit(k_sequences + "ALTER TABLE `t` ALTER COLUMN `id` DROP DEFAULT;\n", {},
                         request("shop", R"j({"op": "rename_sequence", "sequence": "s", "new_name": "ids"})j")));
  EXPECT_EQ((std::vector<std::string>{"RENAME TABLE `s` TO `ids`"}), migration(d));
}

// ---------------------------------------------------------------------------
// merge_alters

namespace {

// `request(schema, edits)` asking for merged ALTER TABLE statements.
std::string merged(const std::string &schema, const std::string &edits) {
  std::string r = request(schema, edits);
  r.insert(1, "\"merge_alters\": true, ");
  return r;
}

// Each statement's clause tags, "|"-separated.
std::vector<std::string> clause_tags(const Edit_result &r) {
  std::vector<std::string> out;
  for (const auto &m : r.migration) {
    std::string t;
    for (const auto &c : m.clauses) {
      t += (t.empty() ? "" : "|") + std::to_string(c.edit) + " " + to_string(c.action) + " " + to_string(c.object) +
           " " + c.name;
    }
    out.push_back(t);
  }
  return out;
}

// An ALTER TABLE statement of `table` with one clause, as migrate_member
// writes it.
Migration_statement alter(size_t edit, const std::string &table, const std::string &spec, Alter_names n = {}) {
  Migration_statement m;
  m.edit = edit;
  m.sql = "ALTER TABLE `" + table + "` " + spec;
  m.action = Migration_action::add;
  m.object = Migration_object::column;
  m.name = "c";
  m.table = table;
  m.spec = spec;
  m.names = {std::move(n)};
  return m;
}

std::vector<std::string> merged_sql(std::vector<Migration_statement> m) {
  Edit_result r;
  r.migration = std::move(m);
  merge_alter_statements(r.migration);
  return migration(r);
}

}  // namespace

TEST(Schema_edit, merge_alters_request) {
  const auto r = parse_edit_request(merged("s", rename_table("t", "u")));
  ASSERT_TRUE(std::holds_alternative<Edit_request>(r));
  EXPECT_TRUE(std::get<Edit_request>(r).merge_alters);
  EXPECT_FALSE(std::get<Edit_request>(parse_edit_request(request("s", rename_table("t", "u")))).merge_alters);
  std::string bad = request("s", rename_table("t", "u"));
  bad.insert(1, "\"merge_alters\": 1, ");
  EXPECT_EQ("bad-request", std::get<Edit_error>(parse_edit_request(bad)).kind);
  rapidjson::Document d;
  d.Parse(edit_ops_json().c_str());
  ASSERT_TRUE(d.HasMember("merge_alters"));
  EXPECT_TRUE(d["merge_alters"].GetBool());
}

// What the Table Editor's Save sends: one statement, every clause tagged.
TEST(Schema_edit, merge_alters_one_table) {
  const std::string edits = R"j({"op": "add_column", "table": "orders", "column": {"name": "qty", "type": "INT"}},
      {"op": "add_index", "table": "orders", "index": {"name": "ix_qty", "kind": "index", "columns": ["qty"]}},
      {"op": "set_table_options", "table": "orders", "options": {"comment": "all orders"}})j";
  // Without the flag: as before, no clauses, nothing more in the output.
  const auto plain = ok(edit(k_shop, {}, request("shop", edits)));
  EXPECT_EQ(3u, plain.migration.size());
  const std::string plain_json = edit_result_json(plain, "-", "");
  EXPECT_EQ(std::string::npos, plain_json.find("\"clauses\"")) << plain_json;
  EXPECT_EQ(std::string::npos, plain_json.find("\"spec\"")) << plain_json;

  const auto r = ok(edit(k_shop, {}, merged("shop", edits)));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` ADD COLUMN `qty` INT, ADD INDEX `ix_qty` (`qty`), "
                                     "COMMENT='all orders'"},
            migration(r));
  EXPECT_EQ(Tags{"alter table orders (orders)"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"0 add column qty|1 add index ix_qty|2 alter table_options orders"},
            clause_tags(r));
  ASSERT_EQ(1u, r.migration.size());
  EXPECT_EQ("ADD COLUMN `qty` INT, ADD INDEX `ix_qty` (`qty`), COMMENT='all orders'", r.migration[0].spec);
  // The same text as the edits without the flag.
  EXPECT_EQ(text(plain, ""), text(r, ""));

  rapidjson::Document d;
  d.Parse(edit_result_json(r, "-", "").c_str());
  const auto &m = d["migration"][0];
  EXPECT_STREQ("orders", m["table"].GetString());
  EXPECT_STREQ("ADD COLUMN `qty` INT, ADD INDEX `ix_qty` (`qty`), COMMENT='all orders'", m["spec"].GetString());
  ASSERT_EQ(3u, m["edits"].Size());
  ASSERT_EQ(3u, m["clauses"].Size());
  EXPECT_STREQ("ADD INDEX `ix_qty` (`qty`)", m["clauses"][1]["spec"].GetString());
  EXPECT_STREQ("index", m["clauses"][1]["object"].GetString());
  EXPECT_STREQ("orders", m["clauses"][1]["table"].GetString());
  EXPECT_FALSE(m["clauses"][1].HasMember("new_name"));
}

// A statement left alone still says what it is made of.
TEST(Schema_edit, merge_alters_single_statements) {
  const auto r = ok(edit(k_shop, {}, merged("shop", R"j({"op": "rename_column", "table": "orders", "column": "note", "new_name": "remark"},
      {"op": "rename_table", "table": "orders", "new_name": "order"})j")));
  EXPECT_EQ((Tags{"rename column note (orders) -> remark", "rename table orders -> order"}), tags(r));
  EXPECT_EQ((std::vector<std::string>{"0 rename column note", ""}), clause_tags(r));
  EXPECT_EQ("RENAME COLUMN `note` TO `remark`", r.migration[0].spec);
  EXPECT_TRUE(r.migration[1].spec.empty());
  const std::string json = edit_result_json(r, "-", "");
  EXPECT_NE(std::string::npos, json.find("\"edits\":[0],\"spec\":\"RENAME COLUMN")) << json;
}

TEST(Schema_edit, merge_alters_keeps_the_order_between_tables) {
  // The other table's key goes before and comes back after the column's
  // change; the column's own table's statements merge.
  const auto r = ok(edit(k_shop, {}, merged("shop", R"j({"op": "modify_column", "table": "customer", "column": "id",
      "new_column": {"name": "id", "type": "BIGINT", "nullable": false, "auto_increment": true}},
      {"op": "add_column", "table": "customer", "column": {"name": "email", "type": "VARCHAR(80)"}},
      {"op": "modify_column", "table": "orders", "column": "customer_id",
       "new_column": {"name": "customer_id", "type": "BIGINT", "nullable": false}})j")));
  // `email` stays after the key that references its table; the key added
  // and then dropped again stays two statements, and so does the key
  // dropped and then added again (error 1826 with foreign_key_checks=0).
  EXPECT_EQ((std::vector<std::string>{
                "ALTER TABLE `orders` DROP FOREIGN KEY `fk_orders_customer`",
                "ALTER TABLE `customer` MODIFY COLUMN `id` BIGINT NOT NULL AUTO_INCREMENT",
                "ALTER TABLE `orders` ADD CONSTRAINT `fk_orders_customer` FOREIGN KEY (`customer_id`) REFERENCES `customer` (`id`)",
                "ALTER TABLE `customer` ADD COLUMN `email` VARCHAR(80)",
                "ALTER TABLE `orders` DROP FOREIGN KEY `fk_orders_customer`, MODIFY COLUMN `customer_id` BIGINT NOT NULL",
                "ALTER TABLE `orders` ADD CONSTRAINT `fk_orders_customer` FOREIGN KEY (`customer_id`) REFERENCES `customer` (`id`)"}),
            migration(r));
  EXPECT_EQ((std::vector<std::string>{"0 drop foreign_key fk_orders_customer", "0 alter column id",
                                      "0 add foreign_key fk_orders_customer", "1 add column email",
                                      "2 drop foreign_key fk_orders_customer|2 alter column customer_id",
                                      "2 add foreign_key fk_orders_customer"}),
            clause_tags(r));
}

// Moves as the Table Editor sends them, then an add: one statement, each
// AFTER reading the table as the clauses before it left it (checked on
// MariaDB 12.3: test_edit.py Column_moves_on_a_server).  A column an
// earlier clause places another after does not move in that statement.
TEST(Schema_edit, merge_alters_column_moves) {
  const std::string t = "CREATE TABLE t (a INT, b INT, c INT);\n";
  const auto r = ok(edit(t, {}, merged("", R"j({"op": "modify_column", "table": "t", "column": "c",
      "new_column": {"name": "c", "type": "INT"}, "first": true},
      {"op": "modify_column", "table": "t", "column": "b", "new_column": {"name": "b", "type": "BIGINT"}, "after": "c"},
      {"op": "add_column", "table": "t", "column": {"name": "d", "type": "INT"}, "after": "b"})j")));
  EXPECT_EQ("CREATE TABLE t (c INT, b BIGINT, d INT, a INT);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` INT FIRST, MODIFY COLUMN `b` BIGINT AFTER `c`, "
                                     "ADD COLUMN `d` INT AFTER `b`"},
            migration(r));
  const auto r2 = ok(edit(t, {}, merged("", R"j({"op": "modify_column", "table": "t", "column": "a",
      "new_column": {"name": "a", "type": "INT"}, "after": "b"},
      {"op": "modify_column", "table": "t", "column": "b", "new_column": {"name": "b", "type": "INT"}, "first": true})j")));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `a` INT AFTER `b`",
                                      "ALTER TABLE `t` MODIFY COLUMN `b` INT FIRST"}),
            migration(r2));
}

// The pairs of clauses MariaDB 12.3 refuses, or runs differently, in one
// statement stay apart.
TEST(Schema_edit, merge_alters_conflicts) {
  auto sqls = [](const std::string &script, const std::string &edits) {
    return migration(ok(edit(script, {}, merged("", edits))));
  };
  const std::string t = "CREATE TABLE t (id INT PRIMARY KEY, a INT, b INT, KEY ia (a));\n";
  // A column renamed, then changed (MODIFY of either name fails).
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `a` TO `c`, ADD INDEX `ic` (`c`)",
                                      "ALTER TABLE `t` MODIFY COLUMN `c` BIGINT"}),
            sqls(t, R"j({"op": "rename_column", "table": "t", "column": "a", "new_name": "c"},
      {"op": "add_index", "table": "t", "index": {"name": "ic", "kind": "index", "columns": ["c"]}},
      {"op": "modify_column", "table": "t", "column": "c", "new_column": {"name": "c", "type": "BIGINT"}})j"));
  // Changed twice.
  EXPECT_EQ(2u, sqls(t, R"j({"op": "modify_column", "table": "t", "column": "b", "new_column": {"name": "b", "type": "BIGINT"}},
      {"op": "modify_column", "table": "t", "column": "b", "new_column": {"name": "b", "type": "INT"}})j").size());
  // Added, then dropped; dropped, then added.
  EXPECT_EQ(2u, sqls(t, R"j({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT"}},
      {"op": "drop_column", "table": "t", "column": "c"})j").size());
  EXPECT_EQ(2u, sqls(t, R"j({"op": "drop_column", "table": "t", "column": "b"},
      {"op": "add_column", "table": "t", "column": {"name": "b", "type": "INT"}})j").size());
  // An index dropped and added again under its name is one statement; one
  // added and dropped is not.
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` DROP INDEX `ia`, ADD UNIQUE INDEX `ia` (`a`, `b`)"},
            sqls(t, R"j({"op": "drop_index", "table": "t", "name": "ia"},
      {"op": "add_index", "table": "t", "index": {"name": "ia", "kind": "unique", "columns": ["a", "b"]}})j"));
  EXPECT_EQ(2u, sqls(t, R"j({"op": "add_index", "table": "t", "index": {"name": "ib", "kind": "index", "columns": ["b"]}},
      {"op": "drop_index", "table": "t", "name": "ib"})j").size());
  // A foreign key dropped and added again under its name is not: with
  // foreign_key_checks=0, as MSM deploys, MariaDB refuses it (error 1826)
  // unless ALGORITHM=COPY.
  const std::string fk = "CREATE TABLE p (id INT PRIMARY KEY);\n"
                         "CREATE TABLE c (pid INT, CONSTRAINT fk FOREIGN KEY (pid) REFERENCES p (id));\n";
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `c` DROP FOREIGN KEY `fk`",
                                      "ALTER TABLE `c` ADD CONSTRAINT `fk` FOREIGN KEY (`pid`) REFERENCES `p` (`id`) ON DELETE CASCADE"}),
            sqls(fk, R"j({"op": "drop_foreign_key", "table": "c", "name": "fk"},
      {"op": "add_foreign_key", "table": "c", "foreign_key": {"name": "fk", "columns": ["pid"],
       "references": {"table": "p", "columns": ["id"]}, "on_delete": "CASCADE"}})j"));
  // A foreign key dropped, then the index of its name, is one statement.
  const std::string fki = "CREATE TABLE p (id INT PRIMARY KEY);\n"
                          "CREATE TABLE c (pid INT, KEY fk (pid), CONSTRAINT fk FOREIGN KEY (pid) REFERENCES p (id));\n";
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `c` DROP FOREIGN KEY `fk`, DROP INDEX `fk`"},
            sqls(fki, R"j({"op": "drop_foreign_key", "table": "c", "name": "fk"},
      {"op": "drop_index", "table": "c", "name": "fk"})j"));
  // A DEFAULT expression may name a column another clause renames.
  EXPECT_EQ(2u, sqls(t, R"j({"op": "add_column", "table": "t", "column": {"name": "g", "type": "INT", "default": "(b + 1)"}},
      {"op": "rename_column", "table": "t", "column": "b", "new_name": "bb"})j").size());
  EXPECT_EQ(1u, sqls(t, R"j({"op": "add_column", "table": "t", "column": {"name": "g", "type": "INT", "default": "-1"}},
      {"op": "rename_column", "table": "t", "column": "b", "new_name": "bb"})j").size());
  // A foreign key on its own table cannot come back in the statement that
  // changes the column it references (errno 150).
  const std::string u = "CREATE TABLE u (id INT NOT NULL PRIMARY KEY, parent INT,\n"
                        "  CONSTRAINT fk_u FOREIGN KEY (parent) REFERENCES u (id));\n";
  // Nor be dropped in the statement that added it, nor be added again in
  // the one that dropped it.
  EXPECT_EQ((std::vector<std::string>{
                "ALTER TABLE `u` DROP FOREIGN KEY `fk_u`, MODIFY COLUMN `id` BIGINT NOT NULL",
                "ALTER TABLE `u` ADD CONSTRAINT `fk_u` FOREIGN KEY (`parent`) REFERENCES `u` (`id`)",
                "ALTER TABLE `u` DROP FOREIGN KEY `fk_u`, MODIFY COLUMN `parent` BIGINT",
                "ALTER TABLE `u` ADD CONSTRAINT `fk_u` FOREIGN KEY (`parent`) REFERENCES `u` (`id`)"}),
            sqls(u, R"j({"op": "modify_column", "table": "u", "column": "id", "new_column": {"name": "id", "type": "BIGINT", "nullable": false}},
      {"op": "modify_column", "table": "u", "column": "parent", "new_column": {"name": "parent", "type": "BIGINT"}})j"));
}

TEST(Schema_edit, merge_alter_statements) {
  Alter_names add_c;
  add_c.defines = {"c"};
  Alter_names index_c;
  index_c.refers = {"c"};
  index_c.keys = {{"ic", false, true}};
  Alter_names fk_to_t;
  fk_to_t.keys = {{"fk", true, true}};
  fk_to_t.tables = {"t"};
  // Past an ALTER TABLE of a table neither depends on.
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` ADD COLUMN `c` INT, ADD INDEX `ic` (`c`)",
                                      "ALTER TABLE `w` ADD COLUMN `c` INT"}),
            merged_sql({alter(0, "t", "ADD COLUMN `c` INT", add_c), alter(1, "w", "ADD COLUMN `c` INT", add_c),
                        alter(2, "t", "ADD INDEX `ic` (`c`)", index_c)}));
  // Not past one whose foreign key references the table, nor past one the
  // statement's foreign key references.
  EXPECT_EQ(3u, merged_sql({alter(0, "t", "ADD COLUMN `c` INT", add_c), alter(1, "w", "ADD CONSTRAINT ...", fk_to_t),
                            alter(2, "t", "ADD INDEX `ic` (`c`)", index_c)})
                    .size());
  Alter_names fk_to_w = fk_to_t;
  fk_to_w.tables = {"w"};
  EXPECT_EQ(3u, merged_sql({alter(0, "t", "ADD COLUMN `c` INT", add_c), alter(1, "w", "ADD COLUMN `c` INT", add_c),
                            alter(2, "t", "ADD CONSTRAINT ...", fk_to_w)})
                    .size());
  // Not past any other statement.
  Migration_statement rename;
  rename.sql = "RENAME TABLE `x` TO `y`";
  rename.action = Migration_action::rename;
  EXPECT_EQ(3u, merged_sql({alter(0, "t", "ADD COLUMN `c` INT", add_c), rename, alter(2, "t", "ADD INDEX `ic` (`c`)", index_c)})
                    .size());
  // Table names tell case apart (they do on Linux).
  EXPECT_EQ(2u, merged_sql({alter(0, "t", "ADD COLUMN `c` INT", add_c), alter(1, "T", "ADD INDEX `ic` (`c`)", index_c)}).size());
}


// ---------------------------------------------------------------------------
// Replacing a view, routine, trigger or event

TEST(Schema_edit, replace_view_keeps_its_form_and_place) {
  const std::string script =
      "CREATE TABLE t (id INT, a INT);\n"
      "CREATE VIEW v AS SELECT id FROM t;\n"
      "\n"
      "-- v, again\n"
      "DROP VIEW IF EXISTS v;\n"
      "CREATE VIEW v AS SELECT a FROM t;\n"
      "\n"
      "-- widen v\n"
      "ALTER VIEW v AS SELECT id, a FROM t;\n"
      "CREATE OR REPLACE VIEW w AS SELECT 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "v", "definition": "SELECT a AS b FROM t"}})j")));
  // The last CREATE is rewritten after its DROP, the earlier one stays, the
  // ALTER VIEW goes with its comment.
  EXPECT_EQ("CREATE TABLE t (id INT, a INT);\n"
            "CREATE VIEW v AS SELECT id FROM t;\n"
            "\n"
            "-- v, again\n"
            "DROP VIEW IF EXISTS v;\n"
            "CREATE VIEW v AS SELECT a AS b FROM t;\n"
            "CREATE OR REPLACE VIEW w AS SELECT 1;\n",
            text(r, ""));
  EXPECT_EQ(Tags{"create view v"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"CREATE OR REPLACE VIEW v AS SELECT a AS b FROM t"}, migration(r));
  EXPECT_EQ(std::vector<std::string>{"alter-removed"}, note_kinds(r));

  // OR REPLACE stays, and the script's spelling of the name: a replace
  // renames nothing (view names may tell case apart).
  const auto r2 = ok(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "W", "definition": "SELECT 2"}})j")));
  EXPECT_NE(std::string::npos, text(r2, "").find("CREATE OR REPLACE VIEW w AS SELECT 2;\n"));
  EXPECT_EQ(Tags{"create view w"}, tags(r2));
  EXPECT_TRUE(note_kinds(r2).empty());

  EXPECT_EQ("unknown-object", failed(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "x", "definition": "SELECT 1"}})j"))).kind);
  EXPECT_EQ("bad-request", failed(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "v", "definition": "SELECT FROM"}})j"))).kind);
}

TEST(Schema_edit, replace_routine_in_or_out_of_a_delimiter_block) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "DELIMITER $$\n"
      "CREATE PROCEDURE p()\nBEGIN\n  SELECT 1;\nEND$$\n"
      "DELIMITER ;\n"
      "ALTER PROCEDURE p COMMENT 'old';\n"
      "DROP FUNCTION IF EXISTS f;\n"
      "CREATE FUNCTION f() RETURNS INT RETURN 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "replace_routine", "routine": {"name": "p", "kind": "procedure", "body": "BEGIN\n  SELECT 2;\nEND"}},
      {"op": "replace_routine", "routine": {"name": "f", "kind": "function", "returns": "INT", "body": "BEGIN\n  RETURN 2;\nEND"}})j")));
  // p stays in its block; f, whose body now holds ";", gets one after its DROP.
  EXPECT_EQ("CREATE TABLE t (a INT);\n"
            "DELIMITER $$\n"
            "CREATE PROCEDURE p()\nBEGIN\n  SELECT 2;\nEND$$\n"
            "DELIMITER ;\n"
            "DROP FUNCTION IF EXISTS f;\n"
            "DELIMITER $$\n"
            "CREATE FUNCTION f() RETURNS INT\nBEGIN\n  RETURN 2;\nEND$$\n"
            "DELIMITER ;\n",
            text(r, ""));
  EXPECT_EQ((Tags{"create procedure p", "create function f"}), tags(r));
  EXPECT_EQ((std::vector<std::string>{"CREATE OR REPLACE PROCEDURE p()\nBEGIN\n  SELECT 2;\nEND",
                                      "CREATE OR REPLACE FUNCTION f() RETURNS INT\nBEGIN\n  RETURN 2;\nEND"}),
            migration(r));
  EXPECT_EQ((std::vector<std::string>{"alter-removed", "routine-created", "routine-created"}), note_kinds(r));
  // Of its own kind only.
  EXPECT_EQ("unknown-object",
            failed(edit(script, {}, request("", R"j({"op": "replace_routine", "routine": {"name": "p", "kind": "function", "returns": "INT", "body": "RETURN 1"}})j"))).kind);
}

TEST(Schema_edit, replace_routine_in_an_included_file) {
  const Files files = {{"a.sql", "CREATE TABLE t (a INT);\nCREATE PROCEDURE p() SELECT 1;\n"}};
  const auto r = ok(edit("SOURCE 'a.sql';\n", files,
                         request("", R"j({"op": "replace_routine", "routine": {"name": "p", "kind": "procedure", "body": "SELECT 2"}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nCREATE PROCEDURE p() SELECT 2;\n", text(r, "a.sql"));
  EXPECT_EQ(0u, edit_count(r, ""));
}

TEST(Schema_edit, replace_trigger) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE TABLE u (a INT);\n"
      "CREATE TRIGGER t1 BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW FOLLOWS t1 SET NEW.a = 2;\n"
      "CREATE TABLE late (a INT);\n";
  auto replace = [&](const std::string &trigger) {
    return edit(script, {}, request("", R"j({"op": "replace_trigger", "trigger": )j" + trigger + "}"));
  };
  const auto r = ok(replace(R"j({"name": "t1", "timing": "BEFORE", "events": "INSERT OR UPDATE", "table": "t", "body": "SET NEW.a = 3"})j"));
  EXPECT_NE(std::string::npos, text(r, "").find("CREATE TRIGGER t1 BEFORE INSERT OR UPDATE ON t FOR EACH ROW SET NEW.a = 3;\n"));
  EXPECT_EQ(Tags{"create trigger t1"}, tags(r));
  EXPECT_EQ(std::vector<std::string>{"trigger-created"}, note_kinds(r));
  // t2 follows t1: t1 keeps its table, timing and the events of t2.
  EXPECT_EQ("referenced", failed(replace(R"j({"name": "t1", "timing": "AFTER", "events": "INSERT", "table": "t", "body": "SET @a = 1"})j")).kind);
  EXPECT_EQ("referenced", failed(replace(R"j({"name": "t1", "timing": "BEFORE", "events": "INSERT", "table": "u", "body": "SET @a = 1"})j")).kind);
  // Not after itself, nor before its table.
  EXPECT_EQ("unknown-object", failed(replace(R"j({"name": "t2", "timing": "BEFORE", "events": "INSERT", "table": "t", "body": "SET @a = 1", "order": {"kind": "FOLLOWS", "trigger": "t2"}})j")).kind);
  EXPECT_EQ("unknown-object", failed(replace(R"j({"name": "t2", "timing": "BEFORE", "events": "INSERT", "table": "late", "body": "SET @a = 1"})j")).kind);
  EXPECT_EQ("unknown-object", failed(replace(R"j({"name": "t3", "timing": "BEFORE", "events": "INSERT", "table": "t", "body": "SET @a = 1"})j")).kind);
  // Nor before the trigger it follows.
  EXPECT_EQ("unknown-object", failed(edit("CREATE TABLE t (a INT);\n"
                                          "CREATE TRIGGER t1 BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
                                          "CREATE TRIGGER t2 BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 2;\n",
                                          {}, request("", R"j({"op": "replace_trigger", "trigger": {"name": "t1", "timing": "BEFORE", "events": "INSERT", "table": "t", "body": "SET @a = 1", "order": {"kind": "FOLLOWS", "trigger": "t2"}}})j"))).kind);
}

TEST(Schema_edit, replace_event) {
  const std::string script =
      "CREATE EVENT e ON SCHEDULE EVERY 1 DAY DO SELECT 1;\n"
      "ALTER EVENT e DISABLE;\n"
      "CREATE EVENT old ON SCHEDULE EVERY 1 DAY DO SELECT 1;\n"
      "ALTER EVENT old RENAME TO renamed;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "replace_event", "event": {"name": "e", "schedule": "EVERY 2 DAY", "status": "DISABLE", "body": "SELECT 2"}})j")));
  EXPECT_EQ(0u, text(r, "").find("CREATE EVENT e ON SCHEDULE EVERY 2 DAY DISABLE DO SELECT 2;\nCREATE EVENT old"));
  EXPECT_EQ((std::vector<std::string>{"alter-removed", "event-created"}), note_kinds(r));
  // Its CREATE names it otherwise.
  EXPECT_EQ("unsupported",
            failed(edit(script, {}, request("", R"j({"op": "replace_event", "event": {"name": "renamed", "schedule": "EVERY 1 DAY", "body": "SELECT 3"}})j"))).kind);
  // Renamed away and back: its CREATE is not the one to rewrite alone.
  EXPECT_EQ("unsupported",
            failed(edit(script + "ALTER EVENT e RENAME TO e2;\nALTER EVENT e2 RENAME TO e;\n", {},
                        request("", R"j({"op": "replace_event", "event": {"name": "e", "schedule": "EVERY 1 DAY", "body": "SELECT 1"}})j"))).kind);
}

TEST(Schema_edit, replace_what_a_rename_named) {
  // v is w, renamed: the CREATE VIEW v was dropped.
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE VIEW v AS SELECT 1;\n"
      "DROP VIEW v;\n"
      "CREATE VIEW w AS SELECT a FROM t;\n"
      "RENAME TABLE w TO v;\n";
  EXPECT_EQ("unsupported",
            failed(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "v", "definition": "SELECT 2"}})j"))).kind);
}

TEST(Schema_edit, replace_routine_into_a_block_at_the_text_end_or_mid_line) {
  // No ";" after the last statement; another statement on its line.
  const auto body = R"j({"op": "replace_routine", "routine": {"name": "p", "kind": "procedure", "body": "BEGIN\n  SELECT 2;\nEND"}})j";
  const auto r = ok(edit("CREATE TABLE t (a INT);\nCREATE PROCEDURE p() SELECT 1", {}, request("", body)));
  EXPECT_EQ("CREATE TABLE t (a INT);\nDELIMITER $$\nCREATE PROCEDURE p()\nBEGIN\n  SELECT 2;\nEND$$\nDELIMITER ;",
            text(r, ""));
  const auto r2 = ok(edit("CREATE TABLE t (a INT); CREATE PROCEDURE p() SELECT 1; SELECT 3;\n", {}, request("", body)));
  EXPECT_EQ("CREATE TABLE t (a INT); \nDELIMITER $$\nCREATE PROCEDURE p()\nBEGIN\n  SELECT 2;\nEND$$\nDELIMITER ;\n SELECT 3;\n",
            text(r2, ""));
}

// CREATE ... IF NOT EXISTS stays one; the migration replaces.
TEST(Schema_edit, replace_keeps_if_not_exists) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE VIEW IF NOT EXISTS v AS SELECT a FROM t;\n"
      "CREATE PROCEDURE IF NOT EXISTS p() SELECT 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "replace_view", "view": {"name": "v", "definition": "SELECT 1 AS b"}},
      {"op": "replace_routine", "routine": {"name": "P", "kind": "procedure", "body": "SELECT 2"}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\n"
            "CREATE VIEW IF NOT EXISTS v AS SELECT 1 AS b;\n"
            "CREATE PROCEDURE IF NOT EXISTS p() SELECT 2;\n",
            text(r, ""));
  EXPECT_EQ((std::vector<std::string>{"CREATE OR REPLACE VIEW v AS SELECT 1 AS b", "CREATE OR REPLACE PROCEDURE p() SELECT 2"}),
            migration(r));
}

// An object sent as the outline has it changes nothing.
TEST(Schema_edit, replace_with_the_current_object_changes_nothing) {
  const std::string script =
      "CREATE TABLE t (a INT);\n"
      "CREATE VIEW v AS SELECT a FROM t WITH LOCAL CHECK OPTION;\n"
      "CREATE PROCEDURE p() SELECT 1;\n"
      "CREATE TRIGGER tr BEFORE INSERT ON t FOR EACH ROW SET NEW.a = 1;\n"
      "CREATE EVENT e ON SCHEDULE EVERY 1 DAY DO SELECT 1;\n";
  const auto r = ok(edit(script, {}, request("", R"j(
      {"op": "replace_view", "view": {"name": "V", "definition": "SELECT a FROM t WITH LOCAL CHECK OPTION", "check_option": "LOCAL"}},
      {"op": "replace_routine", "routine": {"name": "p", "kind": "procedure", "body": "SELECT 1"}},
      {"op": "replace_trigger", "trigger": {"name": "tr", "timing": "BEFORE", "events": "INSERT", "table": "t", "body": "SET NEW.a = 1"}},
      {"op": "replace_event", "event": {"name": "e", "schedule": "EVERY 1 DAY", "body": "SELECT 1"}})j")));
  EXPECT_EQ(script, text(r, ""));
  EXPECT_TRUE(r.migration.empty());
  EXPECT_EQ((std::vector<std::string>{"unchanged", "unchanged", "unchanged", "unchanged"}), note_kinds(r));
}

// A view of the outline goes back as it is: its definition's CHECK OPTION
// is check_option's.
TEST(Schema_edit, a_views_check_option_is_written_once) {
  const std::string script = "CREATE TABLE t (a INT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_view", "view": {"name": "v", "definition": "SELECT a FROM t WITH CASCADED CHECK OPTION", "check_option": "CASCADED"}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT);\nCREATE VIEW v AS SELECT a FROM t WITH CASCADED CHECK OPTION;\n", text(r, ""));
  // One of the other level contradicts check_option.
  EXPECT_EQ("bad-request", failed(edit(script, {}, request("", R"j({"op": "add_view", "view": {"name": "v", "definition": "SELECT a FROM t WITH LOCAL CHECK OPTION", "check_option": "CASCADED"}})j"))).kind);
}

// An index of the outline, with both "columns" and "key_parts", goes back
// as it is; the two must agree.
TEST(Schema_edit, an_index_with_columns_and_key_parts) {
  const std::string script = "CREATE TABLE t (a INT, b TEXT);\n";
  const auto r = ok(edit(script, {}, request("", R"j({"op": "add_index", "table": "t", "index": {"name": "ix", "kind": "index", "columns": ["a", "b"], "key_parts": [{"column": "a", "length": null, "order": null, "expression": null}, {"column": "b", "length": 10}]}})j")));
  EXPECT_EQ("CREATE TABLE t (a INT, b TEXT, INDEX ix (a, b(10)));\n", text(r, ""));
  EXPECT_EQ("bad-request", failed(edit(script, {}, request("", R"j({"op": "add_index", "table": "t", "index": {"name": "ix", "kind": "index", "columns": ["a"], "key_parts": [{"column": "b"}]}})j"))).kind);
}

// A CHECK the outline gives as `(a) OR (b)` is written in parentheses of
// its own: its first "(" closes before its end.
TEST(Schema_edit, a_check_of_two_groups_is_parenthesized) {
  const auto r = ok(edit("", {}, request("", R"j({"op": "add_table", "table": {"name": "t", "columns": [{"name": "a", "type": "INT"}, {"name": "b", "type": "INT"}], "checks": [{"name": "c", "expression": "(a > 0) OR (b = ')(')"}, {"name": "d", "expression": "(a < 10)"}]}})j")));
  EXPECT_NE(std::string::npos, text(r, "").find("CHECK ((a > 0) OR (b = ')('))")) << text(r, "");
  EXPECT_NE(std::string::npos, text(r, "").find("CHECK (a < 10)")) << text(r, "");
}
// ---------------------------------------------------------------------------
// Placement: an add op's `at` and `form`

namespace {

// edit() with the script named "main.sql", as the output names it.
std::variant<Edit_result, Edit_error> edit_main(const std::string &script, const Files &files,
                                                const std::string &request) {
  auto parsed = parse_edit_request(request);
  if (auto *e = std::get_if<Edit_error>(&parsed)) return *e;
  Edit_options o;
  o.source_dir = k_dir;
  o.read = reader(files);
  o.script_file = "main.sql";
  return apply_schema_edits(script, std::get<Edit_request>(parsed), pool(), o);
}

// An `at` member: after (line, character), or at line `line` (character < 0).
std::string at(const std::string &file, int line, int character = -1) {
  const std::string f = "\"at\": {\"file\": \"" + file + "\", ";
  if (character < 0) return f + "\"line\": " + std::to_string(line) + "}";
  return f + "\"after\": {\"line\": " + std::to_string(line) + ", \"character\": " + std::to_string(character) + "}}";
}

std::string add_table_at(const std::string &name, const std::string &placement) {
  return R"({"op": "add_table", "table": {"name": ")" + name + R"(", "columns": [{"name": "id", "type": "INT"}]}, )" +
         placement + "}";
}
std::string add_view_at(const std::string &name, const std::string &placement) {
  return R"({"op": "add_view", "view": {"name": ")" + name + R"(", "definition": "SELECT 1"}, )" + placement + "}";
}
std::string add_procedure_at(const std::string &name, const std::string &placement) {
  return R"({"op": "add_routine", "routine": {"name": ")" + name +
         R"(", "kind": "procedure", "body": "BEGIN SELECT 1; END"}, )" + placement + "}";
}

const std::string k_two_tables =
    "CREATE TABLE a (id INT);\n"
    "\n"
    "CREATE TABLE b (id INT);\n"
    "-- the end\n";

}  // namespace

TEST(Schema_edit, placement_request) {
  auto kind = [](const std::string &edits) {
    const auto r = parse_edit_request(request("", edits));
    return std::holds_alternative<Edit_error>(r) ? std::get<Edit_error>(r).kind + ": " + std::get<Edit_error>(r).message
                                                 : std::string("ok");
  };
  // Read on the six add ops.
  const auto r = parse_edit_request(request("", add_view_at("v", at("x.sql", 3, 7) + R"(, "form": "OR_REPLACE")")));
  ASSERT_TRUE(std::holds_alternative<Edit_request>(r));
  const Schema_edit &e = std::get<Edit_request>(r).edits[0];
  ASSERT_TRUE(e.at.has_value());
  EXPECT_EQ("x.sql", e.at->file);
  EXPECT_FALSE(e.at->before_line);
  EXPECT_EQ(3u, e.at->line);
  EXPECT_EQ(7u, e.at->character);
  EXPECT_EQ("or_replace", e.form);
  const auto l = parse_edit_request(request("", add_table_at("t", at("", 4) + R"(, "form": "create")")));
  ASSERT_TRUE(std::holds_alternative<Edit_request>(l));
  EXPECT_TRUE(std::get<Edit_request>(l).edits[0].at->before_line);
  EXPECT_EQ(4u, std::get<Edit_request>(l).edits[0].at->line);
  EXPECT_EQ("ok", kind(R"({"op": "add_sequence", "sequence": {"name": "q"}, "form": "create", )" + at("", 0) + "}"));
  EXPECT_EQ("ok", kind(R"({"op": "add_event", "event": {"name": "e", "schedule": "EVERY 1 DAY", "body": "DO 1"}, "form": "drop_first"})"));
  EXPECT_EQ("ok", kind(R"({"op": "add_trigger", "trigger": {"name": "g", "table": "t", "timing": "BEFORE", "events": "INSERT", "body": "SET @x = 1"}, "form": "or_replace"})"));
  // Tables and sequences are only created.
  EXPECT_EQ("bad-request", kind(add_table_at("t", R"("form": "or_replace")")).substr(0, 11));
  EXPECT_EQ("bad-request", kind(R"({"op": "add_sequence", "sequence": {"name": "q"}, "form": "drop_first"})").substr(0, 11));
  EXPECT_EQ("bad-request", kind(add_view_at("v", R"("form": "replace")")).substr(0, 11));
  // One of after and line; a file; numbers from 0.
  EXPECT_EQ("bad-request: \"at\" of the add_view edit needs either \"after\" or \"line\"",
            kind(add_view_at("v", R"("at": {"file": "", "line": 1, "after": {"line": 0, "character": 0}})")));
  EXPECT_EQ("bad-request", kind(add_view_at("v", R"("at": {"line": 1})")).substr(0, 11));
  EXPECT_EQ("bad-request", kind(add_view_at("v", R"("at": {"file": "", "line": -1})")).substr(0, 11));
  EXPECT_EQ("bad-request", kind(add_view_at("v", R"("at": {"file": "", "after": {"line": 1}})")).substr(0, 11));
  EXPECT_EQ("bad-request", kind(add_view_at("v", R"("at": {"file": "", "line": 1, "column": 2})")).substr(0, 11));
  // Not on the other ops.
  EXPECT_EQ("bad-request: the replace_view edit has an unknown member \"at\"",
            kind(R"({"op": "replace_view", "view": {"name": "v", "definition": "SELECT 1"}, )" + at("", 0) + "}"));
  EXPECT_EQ("bad-request", kind(R"({"op": "add_column", "table": "t", "column": {"name": "c", "type": "INT"}, "form": "create"})").substr(0, 11));
  // Advertised.
  rapidjson::Document d;
  d.Parse(edit_ops_json().c_str());
  ASSERT_TRUE(d.HasMember("placement"));
  EXPECT_TRUE(d["placement"].GetBool());
  // So are the request's referenced_schemas.
  ASSERT_TRUE(d.HasMember("referenced_schemas"));
  EXPECT_TRUE(d["referenced_schemas"].GetBool());
}

TEST(Schema_edit, placement_after_a_statement) {
  // After a: the end of its outline range, before the delimiter.
  const auto r = ok(edit_main(k_two_tables, {}, request("", add_table_at("c", at("", 0, 23)))));
  EXPECT_EQ("CREATE TABLE a (id INT);\n"
            "CREATE TABLE c (\n  id INT\n);\n"
            "\n"
            "CREATE TABLE b (id INT);\n"
            "-- the end\n",
            text(r, ""));
  EXPECT_EQ((Tags{"create table c"}), tags(r));
  // The script by its output name; after b, with its blank line.
  const auto b = ok(edit_main(k_two_tables, {}, request("", add_table_at("c", at("main.sql", 2, 23)))));
  EXPECT_EQ("CREATE TABLE a (id INT);\n"
            "\n"
            "CREATE TABLE b (id INT);\n"
            "\n"
            "CREATE TABLE c (\n  id INT\n);\n"
            "-- the end\n",
            text(b, ""));
  // Anything else is refused.
  auto refused = [&](const std::string &placement) {
    return failed(edit_main(k_two_tables, {}, request("", add_table_at("c", placement)))).message;
  };
  EXPECT_EQ("(0, 22) of the script is not the end of a statement's range", refused(at("", 0, 22)));
  EXPECT_EQ("(0, 24) of the script is not the end of a statement's range", refused(at("", 0, 24)));
  EXPECT_EQ("(0, 40) of the script is not a position in that line", refused(at("", 0, 40)));
  EXPECT_EQ("(9, 0) of the script is past its end: its last line is 4", refused(at("", 9, 0)));
  EXPECT_EQ("\"at\" names the file \"other.sql\", which is neither the script nor a file it includes",
            refused(at("other.sql", 0, 23)));
}

TEST(Schema_edit, placement_at_a_line) {
  auto placed = [&](int line) { return text(ok(edit_main(k_two_tables, {}, request("", add_view_at("v", at("", line))))), ""); };
  // Before a: a blank line below.
  EXPECT_EQ("CREATE VIEW v AS SELECT 1;\n\nCREATE TABLE a (id INT);\n\nCREATE TABLE b (id INT);\n-- the end\n", placed(0));
  // On the blank line: none needed below, one above.
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE VIEW v AS SELECT 1;\n\nCREATE TABLE b (id INT);\n-- the end\n", placed(1));
  // Before the comment, and at the end (the last line, empty).
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE TABLE b (id INT);\n\nCREATE VIEW v AS SELECT 1;\n\n-- the end\n", placed(3));
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE TABLE b (id INT);\n-- the end\n\nCREATE VIEW v AS SELECT 1;\n", placed(4));
  // Before b: above the blank line, which stays between v and b.
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE VIEW v AS SELECT 1;\n\nCREATE TABLE b (id INT);\n-- the end\n", placed(2));
  // So a drop gives back the text, however many blank lines there were.
  const std::string spaced = "CREATE TABLE a (id INT);\n\n\n\nCREATE TABLE b (id INT);\n";
  const auto added = ok(edit_main(spaced, {}, request("", add_view_at("v", at("", 4)))));
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE VIEW v AS SELECT 1;\n\n\n\nCREATE TABLE b (id INT);\n", text(added, ""));
  EXPECT_EQ(spaced, text(ok(edit_main(text(added, ""), {}, request("", R"({"op": "drop_view", "view": "v"})"))), ""));
  auto refused = [&](const std::string &script, int line) {
    return failed(edit_main(script, {}, request("", add_view_at("v", at("", line))))).message;
  };
  EXPECT_EQ("line 5 of the script is past its end: its last line is 4", refused(k_two_tables, 5));
  EXPECT_EQ("line 1 of the script starts inside a statement", refused("CREATE TABLE a (\n  id INT\n);\n", 1));
  // A comment is no statement: below a block comment (the splitter gives
  // it, its blank lines and the next "--" line as one entry) a line is
  // free; inside the comment, or on its closing line, it is not.
  const std::string commented = "CREATE TABLE a (id INT);\n\n/*\nCREATE TABLE x (id INT);\n*/\n\n\n-- next\n";
  const std::string below = "CREATE TABLE a (id INT);\n\n/*\nCREATE TABLE x (id INT);\n*/\n\n"
                            "CREATE VIEW v AS SELECT 1;\n\n\n-- next\n";
  for (const int line : {5, 6, 7}) {
    EXPECT_EQ(below, text(ok(edit_main(commented, {}, request("", add_view_at("v", at("", line))))), "")) << line;
  }
  EXPECT_EQ("line 3 of the script starts inside a statement", refused(commented, 3));
  EXPECT_EQ("line 4 of the script starts inside a statement", refused(commented, 4));
  // Between a statement's leading comment and its text, too.
  EXPECT_EQ("/* b */\n\nCREATE VIEW v AS SELECT 1;\n\nCREATE TABLE b (id INT);\n",
            text(ok(edit_main("/* b */\nCREATE TABLE b (id INT);\n", {}, request("", add_view_at("v", at("", 1))))), ""));
}

TEST(Schema_edit, placement_at_a_line_quotes_as_the_name_near) {
  // The nearest CREATE above names its object in backticks on its second
  // line, and a later statement defines that view again (MSM Sections 120
  // and 910): still its quoting, not the unquoted CREATE SCHEMA's.
  const std::string script = "CREATE SCHEMA IF NOT EXISTS shop;\nUSE shop;\n\n"
                             "CREATE OR REPLACE SQL SECURITY INVOKER\nVIEW `version` (`major`) AS\nSELECT 0;\n\n"
                             "-- tables\n\n"
                             "USE shop;\nCREATE OR REPLACE VIEW `version` (`major`) AS SELECT 1;\n";
  const auto r = ok(edit_main(script, {}, request("shop", add_table_at("t", at("", 8)))));
  EXPECT_NE(std::string::npos, text(r, "").find("CREATE TABLE `t` (")) << text(r, "");
  // A CREATE's name decides, not a DEFINER in backticks or a leading
  // comment's backticks.
  for (const std::string near : {"CREATE DEFINER=`root`@`%` VIEW other.v AS SELECT 1;\n",
                                 "-- the `v` view\nCREATE VIEW other.v AS SELECT 1;\n"}) {
    const auto u = ok(edit_main("CREATE SCHEMA shop;\nUSE shop;\n\n" + near + "\n", {},
                                request("shop", add_table_at("t", at("", 4 + (near[0] == '-'))))));
    EXPECT_NE(std::string::npos, text(u, "").find("CREATE TABLE t (")) << text(u, "");
  }
}

TEST(Schema_edit, placement_forms) {
  // Without `form`: as the anchor of its own kind, else a plain CREATE.
  const std::string script = "CREATE OR REPLACE VIEW w AS SELECT 2;\n";
  EXPECT_EQ("CREATE OR REPLACE VIEW w AS SELECT 2;\nCREATE OR REPLACE VIEW v AS SELECT 1;\n",
            text(ok(edit_main(script, {}, request("", add_view_at("v", at("", 0, 36))))), ""));
  EXPECT_EQ("CREATE VIEW v AS SELECT 1;\n\nCREATE OR REPLACE VIEW w AS SELECT 2;\n",
            text(ok(edit_main(script, {}, request("", add_view_at("v", at("", 0))))), ""));
  // A form given wins over the anchor's.
  EXPECT_EQ("CREATE OR REPLACE VIEW w AS SELECT 2;\nCREATE VIEW v AS SELECT 1;\n",
            text(ok(edit_main(script, {}, request("", add_view_at("v", at("", 0, 36) + R"(, "form": "create")")))), ""));
  EXPECT_EQ("CREATE OR REPLACE VIEW w AS SELECT 2;\nDROP VIEW IF EXISTS v;\nCREATE VIEW v AS SELECT 1;\n",
            text(ok(edit_main(script, {}, request("", add_view_at("v", at("", 0, 36) + R"(, "form": "drop_first")")))), ""));
  // A routine dropped first, in a block of its own where ";" is the
  // delimiter; the migration is its CREATE.
  const auto p = ok(edit_main(script, {}, request("", add_procedure_at("p", at("", 1) + R"(, "form": "drop_first")"))));
  EXPECT_EQ("CREATE OR REPLACE VIEW w AS SELECT 2;\n"
            "\n"
            "DELIMITER $$\n"
            "DROP PROCEDURE IF EXISTS p$$\n"
            "CREATE PROCEDURE p()\nBEGIN\n  SELECT 1;\nEND$$\n"
            "DELIMITER ;\n",
            text(p, ""));
  EXPECT_EQ((Tags{"create procedure p"}), tags(p));
  EXPECT_EQ(std::vector<std::string>{"routine-created"}, note_kinds(p));
  const auto q = ok(edit_main(script, {}, request("", add_procedure_at("p", at("", 1) + R"(, "form": "or_replace")"))));
  EXPECT_NE(std::string::npos, text(q, "").find("CREATE OR REPLACE PROCEDURE p()")) << text(q, "");
}

TEST(Schema_edit, placement_in_an_msm_script) {
  const std::string script = msm_script(k_section_150);
  // Without `at`: after the view, as it is written, CREATE OR REPLACE.
  const auto d = ok(edit_main(script, {}, request("shop", add_view_at("v", R"("form": "create")"))));
  EXPECT_NE(std::string::npos, text(d, "").find("`customer`%%\n\nCREATE VIEW `v` AS SELECT 1%%\n")) << text(d, "");
  const auto f = ok(edit(script, {}, request("shop", R"({"op": "add_view", "view": {"name": "v", "definition": "SELECT 1"}})")));
  EXPECT_NE(std::string::npos, text(f, "").find("CREATE OR REPLACE VIEW `v` AS SELECT 1%%")) << text(f, "");
  // With `at` and no form: a plain CREATE; at the start of
  // Section 170, in no DELIMITER block.
  const size_t line_170 = static_cast<size_t>(std::count(script.begin(), script.begin() + static_cast<std::ptrdiff_t>(script.find("-- MSM Section 170")), '\n')) - 1;
  const auto a = ok(edit_main(script, {}, request("shop", add_view_at("v", at("", static_cast<int>(line_170))))));
  EXPECT_NE(std::string::npos, text(a, "").find("DELIMITER ;\n\nCREATE VIEW `v` AS SELECT 1;\n\n-- ####")) << text(a, "");
  // In the DELIMITER block, after the procedure: its form, its delimiter.
  const size_t end_line = static_cast<size_t>(std::count(script.begin(), script.begin() + static_cast<std::ptrdiff_t>(script.find("END%%")), '\n'));
  const auto b = ok(edit_main(script, {}, request("shop", add_procedure_at("p", at("", static_cast<int>(end_line), 3)))));
  EXPECT_NE(std::string::npos,
            text(b, "").find("END%%\n\nDROP PROCEDURE IF EXISTS `p`%%\nCREATE PROCEDURE `p`()\nBEGIN\n  SELECT 1;\nEND%%\n\nCREATE OR REPLACE VIEW"))
      << text(b, "");
}

TEST(Schema_edit, placement_in_includes) {
  const std::string script = "CREATE TABLE a (id INT);\nSOURCE 'r.sql';\nSOURCE 'part.sql'[ln2:ln2];\n";
  const std::string r_sql = "CREATE VIEW v1 AS SELECT 1;\n";
  const std::string part = "CREATE VIEW p1 AS SELECT 1;\nCREATE VIEW p2 AS SELECT 2;\nCREATE VIEW p3 AS SELECT 3;\n";
  const Files files{{"r.sql", r_sql}, {"part.sql", part}};
  // By the path relative to the source dir, or as resolved; two adds after
  // one statement keep their order.
  const auto r = ok(edit_main(script, files,
                              request("", add_view_at("v2", at("r.sql", 0, 26)) + ", " +
                                              add_view_at("v3", at(k_dir + "/r.sql", 0, 26)))));
  EXPECT_EQ("CREATE VIEW v1 AS SELECT 1;\nCREATE VIEW v2 AS SELECT 1;\nCREATE VIEW v3 AS SELECT 1;\n", text(r, "r.sql"));
  EXPECT_EQ(script, text(r, ""));
  // At an include's end, and before a SOURCE line of the script; twice at
  // one line, in order.
  const auto e = ok(edit_main(script, files, request("", add_view_at("v2", at("r.sql", 1)) + ", " + add_view_at("v3", at("r.sql", 1)))));
  EXPECT_EQ("CREATE VIEW v1 AS SELECT 1;\n\nCREATE VIEW v2 AS SELECT 1;\n\nCREATE VIEW v3 AS SELECT 1;\n", text(e, "r.sql"));
  const auto s = ok(edit_main(script, files, request("", add_table_at("t", at("", 1)))));
  EXPECT_EQ("CREATE TABLE a (id INT);\n\nCREATE TABLE t (\n  id INT\n);\n\nSOURCE 'r.sql';\nSOURCE 'part.sql'[ln2:ln2];\n",
            text(s, ""));
  // Inside the slice only.
  EXPECT_NE(nullptr, file(ok(edit_main(script, files, request("", add_view_at("v", at("part.sql", 1, 26))))), "part.sql"));
  EXPECT_EQ("(0, 26) of \"part.sql\" is not in the part of the file the script includes",
            failed(edit_main(script, files, request("", add_view_at("v", at("part.sql", 0, 26))))).message);
  EXPECT_EQ("line 3 of \"part.sql\" is not in the part of the file the script includes",
            failed(edit_main(script, files, request("", add_view_at("v", at("part.sql", 3))))).message);
}

TEST(Schema_edit, placement_after_a_statement_a_replace_rewrote) {
  // msm.set_schema_statements: a replace and an add after the replaced
  // object, in one request, `at` taken from the outline before it.
  const std::string views = "CREATE OR REPLACE VIEW v_last AS SELECT 1;\n";
  const auto v = ok(edit_main(views, {}, request("", R"({"op": "replace_view", "view": {"name": "v_last", "definition": "SELECT 2 AS b"}}, )" +
                                                         add_view_at("v_new", at("", 0, 41)))));
  EXPECT_EQ("CREATE OR REPLACE VIEW v_last AS SELECT 2 AS b;\nCREATE OR REPLACE VIEW v_new AS SELECT 1;\n", text(v, ""));
  // The replace wraps the routine in a DELIMITER block: the add goes after
  // it, in the block.
  const std::string routine = "CREATE PROCEDURE p1() SELECT 1;\n";
  const std::string replace =
      R"({"op": "replace_routine", "routine": {"name": "p1", "kind": "procedure", "body": "BEGIN SELECT 2; SELECT 3; END"}}, )";
  const auto r = ok(edit_main(routine, {}, request("", replace + add_procedure_at("p2", at("", 0, 30)))));
  EXPECT_EQ("DELIMITER $$\n"
            "CREATE PROCEDURE p1()\nBEGIN\n  SELECT 2;\n  SELECT 3;\nEND$$\n"
            "CREATE PROCEDURE p2()\nBEGIN\n  SELECT 1;\nEND$$\n"
            "DELIMITER ;\n",
            text(r, ""));
  // A statement an earlier edit dropped is no anchor.
  EXPECT_EQ("an earlier edit changed the text at (0, 30) of the script",
            failed(edit_main(routine, {}, request("", R"({"op": "drop_routine", "routine": "p1"}, )" +
                                                          add_procedure_at("p2", at("", 0, 30))))).message);
  // Also when the drop's text runs into what an add put after it.
  const std::string two = "CREATE VIEW v AS SELECT 1;\n\nCREATE VIEW w AS SELECT 2;\n";
  EXPECT_EQ("an earlier edit changed the text at (0, 25) of the script",
            failed(edit_main(two, {}, request("", add_view_at("x", at("", 0, 25)) + ", " +
                                                      R"({"op": "drop_view", "view": "v"}, )" +
                                                      add_view_at("y", at("", 0, 25)))))
                .message);
}

TEST(Schema_edit, placement_at_an_included_files_end) {
  // An include without a final line break ends where the script goes on:
  // what follows its last statement goes into it, with or without `at`.
  const Files files{{"inc.sql", "CREATE TABLE i (c INT);"}};
  const std::string script = "SOURCE 'inc.sql';\nCREATE TABLE u (id INT);\n";
  const auto a = ok(edit_main(script, files, request("", add_view_at("v", at("inc.sql", 0, 22)))));
  EXPECT_EQ("CREATE TABLE i (c INT);\nCREATE VIEW v AS SELECT 1;", text(a, "inc.sql"));
  EXPECT_EQ(script, text(a, ""));
  const auto t = ok(edit_main("SOURCE 'inc.sql';\nSELECT 1;\n", files,
                              request("", R"({"op": "add_table", "table": {"name": "t", "columns": [{"name": "id", "type": "INT"}]}})")));
  EXPECT_EQ("CREATE TABLE i (c INT);\nCREATE TABLE t (\n  id INT\n);", text(t, "inc.sql"));
}

TEST(Schema_edit, placement_at_a_line_of_a_crlf_file) {
  // The line breaks of the file written to, not the script's.
  const Files files{{"crlf.sql", "CREATE TABLE c1 (id INT);\r\n\r\nCREATE TABLE c2 (id INT);\r\n"}};
  const auto r = ok(edit_main("SOURCE 'crlf.sql';\n", files, request("", add_procedure_at("p", at("crlf.sql", 2)))));
  EXPECT_EQ("CREATE TABLE c1 (id INT);\r\n"
            "\r\n"
            "DELIMITER $$\r\nCREATE PROCEDURE p()\r\nBEGIN\r\n  SELECT 1;\r\nEND$$\r\nDELIMITER ;\r\n"
            "\r\n"
            "CREATE TABLE c2 (id INT);\r\n",
            text(r, "crlf.sql"));
}

TEST(Schema_edit, placement_of_a_trigger_after_its_table) {
  const std::string trigger =
      R"({"op": "add_trigger", "trigger": {"name": "g", "table": "b", "timing": "BEFORE", "events": "INSERT", "body": "SET NEW.id = 1"}, )";
  EXPECT_EQ("\"at\" puts trigger `g` above the CREATE TABLE of `b`, which it needs",
            failed(edit_main(k_two_tables, {}, request("", trigger + at("", 1) + "}"))).message);
  const auto r = ok(edit_main(k_two_tables, {}, request("", trigger + at("", 2, 23) + "}")));
  EXPECT_NE(std::string::npos, text(r, "").find("CREATE TABLE b (id INT);\n\nCREATE TRIGGER g BEFORE INSERT ON b")) << text(r, "");
}

// ---------------------------------------------------------------------------
// replace_table

namespace {

std::string replace_table(const std::string &table, const std::string &renames = "") {
  return R"({"op": "replace_table", "table": )" + table +
         (renames.empty() ? std::string() : R"(, "renames": {"columns": )" + renames + "}") + "}";
}

// k_shop's orders as the outline of an agent's CREATE TABLE gives it: the
// foreign key without its name.
const std::string k_orders = R"j({"name": "orders",
  "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "customer_id", "type": "INT", "nullable": false},
              {"name": "note", "type": "TEXT"}],
  "indexes": [{"kind": "primary", "columns": ["id"]},
              {"name": "ix_note", "kind": "index", "key_parts": [{"column": "note", "length": 10}, {"column": "customer_id"}]}],
  "foreign_keys": [{"columns": ["customer_id"], "references": {"table": "customer", "columns": ["id"]}}],
  "options": {"engine": "InnoDB", "comment": "the orders"}})j";

std::string orders_with(const std::string &from, const std::string &to) { return shop_with_in(k_orders, from, to); }

}  // namespace

TEST(Schema_edit, replace_table_unchanged) {
  const auto r = ok(edit(k_shop, {}, request("shop", replace_table(k_orders))));
  EXPECT_EQ(k_shop, text(r, ""));
  EXPECT_EQ(0u, edit_count(r, ""));
  EXPECT_TRUE(r.migration.empty());
  ASSERT_EQ(std::vector<std::string>{"unchanged"}, note_kinds(r));
  EXPECT_EQ("the table `orders` is as sent: nothing was changed", r.notes[0].message);
  EXPECT_EQ(k_shop.find("CREATE TABLE `orders`"), r.notes[0].at);
  // Spelt otherwise, the same: the server's type, blanks and case of SQL,
  // a key's name given or not, no rule or RESTRICT, ASC or no order.
  const std::string same = R"j({"name": "Orders",
    "columns": [{"name": "id", "type": "INTEGER", "column_type": "int(11)", "nullable": false},
                {"name": "customer_id", "type": "int", "nullable": false}, {"name": "note", "type": "text"}],
    "indexes": [{"name": "PRIMARY", "kind": "primary", "columns": ["id"]},
                {"name": "IX_NOTE", "kind": "index", "key_parts": [{"column": "note", "length": 10, "order": "ASC"}, {"column": "customer_id"}]}],
    "foreign_keys": [{"name": "fk_orders_customer", "columns": ["customer_id"], "references": {"table": "customer", "columns": ["id"]}, "on_delete": "RESTRICT"}],
    "options": {"engine": "innodb", "comment": "the orders"}})j";
  const std::string script = shop_with("`id` INT NOT NULL,\n  `customer_id`", "`id` INT(11) NOT NULL,\n  `customer_id`");
  const auto r2 = ok(edit(script, {}, request("shop", replace_table(same))));
  EXPECT_EQ(std::vector<std::string>{"unchanged"}, note_kinds(r2));
  EXPECT_TRUE(r2.migration.empty());
}

TEST(Schema_edit, replace_table_adds_moves_and_changes_in_one_alter) {
  // A column added, one moved, an index changed: one ALTER TABLE.
  const std::string sent = R"j({"name": "orders",
    "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "note", "type": "TEXT"},
                {"name": "customer_id", "type": "INT", "nullable": false},
                {"name": "total", "type": "DECIMAL(10,2)", "nullable": false, "default": "0"}],
    "indexes": [{"kind": "primary", "columns": ["id"]}, {"name": "ix_note", "kind": "index", "key_parts": [{"column": "note", "length": 20}]}],
    "foreign_keys": [{"columns": ["customer_id"], "references": {"table": "customer", "columns": ["id"]}}],
    "options": {"engine": "InnoDB", "comment": "the orders"}})j";
  const auto r = ok(edit(k_shop, {}, request("shop", replace_table(sent))));
  EXPECT_EQ(shop_with("  `id` INT NOT NULL,\n"
                      "  `customer_id` INT NOT NULL,\n"
                      "  `note` TEXT,\n"
                      "  PRIMARY KEY (`id`),\n"
                      "  INDEX `ix_note` (`note`(10), `customer_id`),\n",
                      "  `id` INT NOT NULL,\n"
                      "  `note` TEXT,\n"
                      "  `customer_id` INT NOT NULL,\n"
                      "  `total` DECIMAL(10,2) NOT NULL DEFAULT 0,\n"
                      "  PRIMARY KEY (`id`),\n"
                      "  INDEX `ix_note` (`note`(20)),\n"),
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` DROP INDEX `ix_note`, "
                                     "ADD COLUMN `total` DECIMAL(10,2) NOT NULL DEFAULT 0 AFTER `customer_id`, "
                                     "MODIFY COLUMN `note` TEXT AFTER `id`, ADD INDEX `ix_note` (`note`(20))"},
            migration(r));
  ASSERT_EQ(1u, r.migration.size());
  EXPECT_EQ((Tags{"drop index ix_note (orders)", "add column total (orders)", "alter column note (orders)",
                  "add index ix_note (orders)"}),
            clause_tags(r.migration[0]));
  for (const auto &c : r.migration[0].clauses) EXPECT_EQ(0u, c.edit);
  EXPECT_TRUE(r.notes.empty());
  const Table *t = table(r, "shop", "orders");
  ASSERT_NE(nullptr, t);
  ASSERT_EQ(4u, t->columns.size());
  EXPECT_EQ("note", t->columns[1].name);
}

TEST(Schema_edit, replace_table_moves_the_fewest_columns) {
  // One column to the front moves that one, not the others; the comment
  // on its line goes with it.
  const std::string script = "CREATE TABLE t (\n  a INT,\n  b INT,\n  c INT, -- the c\n  d INT\n);\n";
  const std::string sent = R"j({"name": "t", "columns": [{"name": "c", "type": "INT"}, {"name": "a", "type": "INT"},
      {"name": "b", "type": "INT"}, {"name": "d", "type": "INT"}]})j";
  const auto r = ok(edit(script, {}, request("", replace_table(sent))));
  EXPECT_EQ("CREATE TABLE t (\n  c INT, -- the c\n  a INT,\n  b INT,\n  d INT\n);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` INT FIRST"}, migration(r));
  // The last column to the front, on one line.
  const auto r2 = ok(edit("CREATE TABLE t (a INT, b INT, c INT);\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "c", "type": "INT"},
                              {"name": "a", "type": "INT"}, {"name": "b", "type": "INT"}]})j"))));
  EXPECT_EQ("CREATE TABLE t (c INT, a INT, b INT);\n", text(r2, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` INT FIRST"}, migration(r2));
  // A column an ALTER TABLE defines moves there.
  const auto r3 = ok(edit("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT;\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "c", "type": "INT"},
                              {"name": "a", "type": "INT"}, {"name": "b", "type": "INT"}]})j"))));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT FIRST;\n", text(r3, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` INT FIRST"}, migration(r3));
  // A column of the CREATE TABLE after one an ALTER TABLE adds: a MODIFY
  // after that statement.
  const auto r4 = ok(edit("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT;\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "b", "type": "INT"},
                              {"name": "c", "type": "INT"}, {"name": "a", "type": "INT"}]})j"))));
  EXPECT_EQ("CREATE TABLE t (a INT, b INT);\nALTER TABLE t ADD COLUMN c INT;\nALTER TABLE t MODIFY COLUMN a INT AFTER c;\n",
            text(r4, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `a` INT AFTER `c`"}, migration(r4));
}

TEST(Schema_edit, replace_table_renames) {
  // Only renamed: RENAME COLUMN, the references follow.
  const std::string renamed = shop_with_in(orders_with(R"({"name": "note", "type": "TEXT"})", R"({"name": "remark", "type": "TEXT"})"),
                                            R"({"column": "note", "length": 10})", R"({"column": "remark", "length": 10})");
  const auto r = ok(edit(k_shop, {}, request("shop", replace_table(renamed, R"({"note": "remark"})"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` RENAME COLUMN `note` TO `remark`"}, migration(r));
  EXPECT_NE(std::string::npos, text(r, "").find("SELECT o.id, o.remark FROM orders o"));
  EXPECT_NE(std::string::npos, text(r, "").find("INDEX `ix_note` (`remark`(10), `customer_id`)"));
  EXPECT_TRUE(r.notes.empty());
  // Renamed and changed: one CHANGE COLUMN.
  std::string sent = orders_with(R"({"name": "note", "type": "TEXT"})", R"({"name": "remark", "type": "MEDIUMTEXT"})");
  sent = shop_with_in(sent, R"({"column": "note", "length": 10})", R"({"column": "remark", "length": 10})");
  const auto r2 = ok(edit(k_shop, {}, request("shop", replace_table(sent, R"({"note": "remark"})"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` CHANGE COLUMN `note` `remark` MEDIUMTEXT"}, migration(r2));
  EXPECT_NE(std::string::npos, text(r2, "").find("  `remark` MEDIUMTEXT,\n"));
  // Without renames: dropped and added, with a note.
  const std::string dropped = orders_with(R"({"name": "note", "type": "TEXT"})", R"({"name": "remark", "type": "TEXT"})");
  const auto r3 = ok(edit(k_shop, {}, request("shop", replace_table(shop_with_in(dropped, R"j("indexes": [{"kind": "primary", "columns": ["id"]},
              {"name": "ix_note", "kind": "index", "key_parts": [{"column": "note", "length": 10}, {"column": "customer_id"}]}])j",
                                                                                        R"j("indexes": [{"kind": "primary", "columns": ["id"]}])j")))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `orders` DROP INDEX `ix_note`, ADD COLUMN `remark` TEXT AFTER `customer_id`, DROP COLUMN `note`"},
            migration(r3));
  EXPECT_EQ((std::vector<std::string>{"possible-rename", "still-referenced", "still-referenced"}), note_kinds(r3));
  EXPECT_EQ("the column `orders`.`note` is dropped and `remark` added with its definition: if it is a rename, send "
            "\"renames\": {\"columns\": {\"note\": \"remark\"}}, else the migration drops its data",
            r3.notes[0].message);
  EXPECT_EQ("orders", r3.notes[0].table);
  EXPECT_EQ("note", r3.notes[0].column);
  EXPECT_EQ("remark", r3.notes[0].new_name);
  EXPECT_TRUE(r3.notes[1].table.empty());
  // In the output, as the script and the table sent spell them.
  const std::string script = "CREATE TABLE `Orders` (id INT, Note TEXT);\n";
  const auto r4 = ok(edit(script, {}, request("", replace_table(R"j({"name": "orders", "columns": [{"name": "id", "type": "INT"},
      {"name": "Remark", "type": "TEXT"}]})j"))));
  rapidjson::Document d;
  d.Parse(edit_result_json(r4, "-", k_dir).c_str());
  ASSERT_TRUE(d.IsObject() && d["notes"].IsArray() && d["notes"].Size() == 1u);
  const auto &n = d["notes"][0];
  EXPECT_STREQ("possible-rename", n["kind"].GetString());
  EXPECT_STREQ("Orders", n["table"].GetString());
  EXPECT_STREQ("Note", n["column"].GetString());
  EXPECT_STREQ("Remark", n["new_name"].GetString());
  // Other notes have none of them.
  rapidjson::Document d3;
  d3.Parse(edit_result_json(r3, "-", k_dir).c_str());
  EXPECT_FALSE(d3["notes"][1].HasMember("table"));
}

TEST(Schema_edit, replace_table_request_errors) {
  auto err = [](const std::string &edit_json, const std::string &script = k_shop) {
    const auto r = edit(script, {}, request(script == k_shop ? "shop" : "", edit_json));
    return std::holds_alternative<Edit_error>(r) ? std::get<Edit_error>(r).kind + ": " + std::get<Edit_error>(r).message : "ok";
  };
  EXPECT_EQ("unknown-object: there is no table `nope`",
            err(replace_table(R"j({"name": "nope", "columns": [{"name": "a", "type": "INT"}]})j")));
  EXPECT_EQ("bad-request: \"renames\" of the replace_table edit renames the column `NOTE` twice",
            err(replace_table(k_orders, R"({"note": "a", "NOTE": "b"})")));
  EXPECT_EQ("bad-request: \"renames\" of the replace_table edit renames two columns to `A`",
            err(replace_table(k_orders, R"({"note": "a", "id": "A"})")));
  EXPECT_EQ("bad-request: the replace_table edit has an unknown member \"at\"",
            err(R"({"op": "replace_table", "table": )" + k_orders + R"(, "at": {"file": ""}})"));
  EXPECT_EQ("bad-request: \"renames\" of the replace_table edit has an unknown member \"indexes\"",
            err(R"({"op": "replace_table", "table": )" + k_orders + R"(, "renames": {"indexes": {}}})"));
  EXPECT_EQ("unknown-object: table `orders` has no column `nope` to rename", err(replace_table(k_orders, R"({"nope": "x"})")));
  EXPECT_EQ("bad-request: the table sent has no column `x`, which `note` is renamed to",
            err(replace_table(k_orders, R"({"note": "x"})")));
  EXPECT_EQ("bad-request: the table sent still has the column `note`, which it renames",
            err(replace_table(orders_with(R"({"name": "id", "type": "INT", "nullable": false})",
                                          R"({"name": "id", "type": "INT", "nullable": false}, {"name": "x", "type": "INT"})"),
                              R"({"note": "x"})")));
  EXPECT_EQ("name-taken: table `orders` has a column `customer_id`: rename it first",
            err(replace_table(R"j({"name": "orders", "columns": [{"name": "id", "type": "INT"}, {"name": "customer_id", "type": "INT"}]})j",
                              R"({"note": "customer_id"})")));
  EXPECT_EQ("unsupported: replace_table cannot change the PARTITION BY clause of `orders`",
            err(replace_table(orders_with(R"("name": "orders",)", R"j("name": "orders", "partitioning": "PARTITION BY HASH (id)",)j"))));
  EXPECT_EQ("unsupported: replace_table cannot change WITH SYSTEM VERSIONING of `orders`",
            err(replace_table(orders_with(R"("name": "orders",)", R"("name": "orders", "system_versioning": true,)"))));
  EXPECT_EQ("unknown-object: an index of `orders` names the column `nope`, which the table sent does not have",
            err(replace_table(orders_with(R"({"kind": "primary", "columns": ["id"]})", R"({"kind": "primary", "columns": ["nope"]})"))));
  EXPECT_EQ("unsupported: the columns of `l` are not known (CREATE TABLE ... AS or LIKE)",
            err(replace_table(R"j({"name": "l", "columns": [{"name": "a", "type": "INT"}]})j"),
                "CREATE TABLE t (a INT);\nCREATE TABLE l AS SELECT * FROM t;\n"));
  // A column another table's foreign key uses stays.
  EXPECT_EQ("referenced: a foreign key of `orders` uses the column `customer`.`id`",
            err(replace_table(R"j({"name": "customer", "columns": [{"name": "name", "type": "VARCHAR(45)", "nullable": false}]})j")));
}

TEST(Schema_edit, replace_table_foreign_keys_and_checks) {
  const std::string script =
      "CREATE TABLE p (id INT PRIMARY KEY);\n"
      "CREATE TABLE t (\n"
      "  id INT PRIMARY KEY,\n"
      "  p_id INT,\n"
      "  n INT CHECK (n > 0),\n"
      "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id),\n"
      "  CONSTRAINT c_n CHECK (n < 100),\n"
      "  CHECK (n <> 50)\n"
      ");\n";
  const std::string sent = R"j({"name": "t",
    "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "p_id", "type": "INT"}, {"name": "n", "type": "INT"}],
    "indexes": [{"kind": "primary", "columns": ["id"]}],
    "foreign_keys": [{"name": "fk_t_p", "columns": ["p_id"], "references": {"table": "p", "columns": ["id"]}, "on_delete": "CASCADE"}],
    "checks": [{"expression": "n >= 0", "column": "n"}, {"name": "c_n", "expression": "n < 1000"}, {"expression": "n <> 7"}]})j";
  const auto r = ok(edit(script, {}, request("", replace_table(sent))));
  EXPECT_EQ(
      "CREATE TABLE p (id INT PRIMARY KEY);\n"
      "CREATE TABLE t (\n"
      "  id INT PRIMARY KEY,\n"
      "  p_id INT,\n"
      "  n INT CHECK (n >= 0),\n"
      "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id) ON DELETE CASCADE,\n"
      "  CONSTRAINT c_n CHECK (n < 1000),\n"
      "  CONSTRAINT chk_t CHECK (n <> 7)\n"
      ");\n",
      text(r, ""));
  // A foreign key dropped and added under its name cannot be one statement
  // (1826); nor a check.
  EXPECT_EQ((std::vector<std::string>{
                "ALTER TABLE `t` DROP FOREIGN KEY `fk_t_p`, DROP CONSTRAINT `c_n`, MODIFY COLUMN `n` INT CHECK (n >= 0)",
                "ALTER TABLE `t` ADD CONSTRAINT `c_n` CHECK (n < 1000), ADD CONSTRAINT `chk_t` CHECK (n <> 7), "
                "ADD CONSTRAINT `fk_t_p` FOREIGN KEY (`p_id`) REFERENCES `p` (`id`) ON DELETE CASCADE"}),
            migration(r));
  // The unnamed check: its server name is not known.
  EXPECT_EQ(std::vector<std::string>{"no-migration"}, note_kinds(r));
}

TEST(Schema_edit, replace_table_auto_increment) {
  // A new AUTO_INCREMENT key column comes with its key in one statement.
  const auto r = ok(edit("CREATE TABLE t (\n  a INT\n);\n", {}, request("", replace_table(R"j({"name": "t",
      "columns": [{"name": "id", "type": "INT", "nullable": false, "auto_increment": true}, {"name": "a", "type": "INT"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}]})j"))));
  EXPECT_EQ("CREATE TABLE t (\n  id INT NOT NULL AUTO_INCREMENT,\n  a INT,\n  PRIMARY KEY (id)\n);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` ADD COLUMN `id` INT NOT NULL AUTO_INCREMENT FIRST, ADD PRIMARY KEY (`id`)"},
            migration(r));
  // AUTO_INCREMENT goes before the key it needs.
  const auto r2 = ok(edit("CREATE TABLE t (\n  id INT NOT NULL AUTO_INCREMENT PRIMARY KEY,\n  a INT\n);\n", {},
                          request("", replace_table(R"j({"name": "t",
      "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "a", "type": "INT"}]})j"))));
  EXPECT_EQ("CREATE TABLE t (\n  id INT NOT NULL,\n  a INT\n);\n", text(r2, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `id` INT NOT NULL, DROP PRIMARY KEY"}, migration(r2));
  // An existing column becomes the AUTO_INCREMENT key.
  const auto r3 = ok(edit("CREATE TABLE t (\n  id INT NOT NULL,\n  a INT\n);\n", {}, request("", replace_table(R"j({"name": "t",
      "columns": [{"name": "id", "type": "INT", "nullable": false, "auto_increment": true}, {"name": "a", "type": "INT"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}]})j"))));
  EXPECT_EQ("CREATE TABLE t (\n  id INT NOT NULL AUTO_INCREMENT,\n  a INT,\n  PRIMARY KEY (id)\n);\n", text(r3, ""));
  // Two statements: merge_alter_statements has not tried a key, then a
  // change of its column.
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` ADD PRIMARY KEY (`id`)",
                                      "ALTER TABLE `t` MODIFY COLUMN `id` INT NOT NULL AUTO_INCREMENT"}),
            migration(r3));
}

TEST(Schema_edit, replace_table_keeps_a_column_in_the_create_table) {
  // Found by schema_edit_fuzz: the CREATE TABLE's only column goes, an
  // ALTER TABLE adds the other.  A column that comes goes into the CREATE
  // TABLE first; without one, the drop cannot be written there.
  const std::string script = "CREATE TABLE t (a INT);\nALTER TABLE t ADD COLUMN g INT;\n";
  const auto r = ok(edit(script, {}, request("", replace_table(R"j({"name": "t", "columns": [{"name": "b", "type": "INT"},
      {"name": "g", "type": "INT"}]})j"))));
  EXPECT_EQ("CREATE TABLE t (b INT);\nALTER TABLE t ADD COLUMN g INT;\n", text(r, ""));
  const auto e = failed(edit(script, {}, request("", replace_table(R"j({"name": "t", "columns": [{"name": "g", "type": "INT"}]})j"))));
  EXPECT_EQ("unsupported", e.kind);
  EXPECT_EQ("`a` is the only column the CREATE TABLE of `t` defines (ALTER TABLE adds the others): it cannot be dropped there",
            e.message);
}

TEST(Schema_edit, replace_table_keeps_not_null_when_the_key_moves) {
  // Found by schema_edit_fuzz: a primary key's column is NOT NULL without
  // saying so; when the key goes elsewhere, the definition must say it.
  const auto r = ok(edit("CREATE TABLE t (\n  c INT,\n  d INT NOT NULL,\n  PRIMARY KEY (c)\n);\n", {},
                         request("", replace_table(R"j({"name": "t", "columns": [{"name": "c", "type": "INT", "nullable": false},
                             {"name": "d", "type": "INT", "nullable": false}], "indexes": [{"kind": "primary", "columns": ["d"]}]})j"))));
  EXPECT_EQ("CREATE TABLE t (\n  c INT NOT NULL,\n  d INT NOT NULL,\n  PRIMARY KEY (d)\n);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `c` INT NOT NULL, DROP PRIMARY KEY, ADD PRIMARY KEY (`d`)"},
            migration(r));
}

TEST(Schema_edit, replace_table_primary_key_changes) {
  auto replaced = [](const std::string &script, const std::string &table) {
    return ok(edit(script, {}, request("", replace_table(table))));
  };
  // A column leaving the key and nullable: the server keeps a key's column
  // NOT NULL, so it changes once out of the key.
  const auto r = replaced("CREATE TABLE t (\n  a INT,\n  b INT,\n  PRIMARY KEY (a, b)\n);\n",
                          R"j({"name": "t", "columns": [{"name": "a", "type": "INT", "nullable": false}, {"name": "b", "type": "INT"}],
                               "indexes": [{"kind": "primary", "columns": ["a"]}]})j");
  EXPECT_EQ("CREATE TABLE t (\n  a INT,\n  b INT,\n  PRIMARY KEY (a)\n);\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` DROP PRIMARY KEY, ADD PRIMARY KEY (`a`), MODIFY COLUMN `b` INT"},
            migration(r));
  // A key with a COMMENT: its columns change, the old COMMENT goes with
  // the old key; or the key sent is written whole.
  const std::string commented = "CREATE TABLE t (\n  a INT,\n  b INT NOT NULL,\n  PRIMARY KEY (a) COMMENT 'x'\n);\n";
  const std::string columns = R"j("columns": [{"name": "a", "type": "INT", "nullable": false}, {"name": "b", "type": "INT", "nullable": false}])j";
  const auto r2 = replaced(commented, R"j({"name": "t", )j" + columns + R"j(, "indexes": [{"kind": "primary", "columns": ["a", "b"]}]})j");
  EXPECT_EQ("CREATE TABLE t (\n  a INT,\n  b INT NOT NULL,\n  PRIMARY KEY (a, b)\n);\n", text(r2, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` DROP PRIMARY KEY, ADD PRIMARY KEY (`a`, `b`)"}, migration(r2));
  const auto r3 = replaced(commented, R"j({"name": "t", )j" + columns +
                                          R"j(, "indexes": [{"kind": "primary", "columns": ["a", "b"], "comment": "y"}]})j");
  EXPECT_EQ("CREATE TABLE t (\n  a INT,\n  b INT NOT NULL,\n  PRIMARY KEY (a, b) COMMENT 'y'\n);\n", text(r3, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` DROP PRIMARY KEY, ADD PRIMARY KEY (`a`, `b`) COMMENT 'y'"}, migration(r3));
  // NOT NULL in the column's CHECK is not its own.
  const auto r4 = replaced("CREATE TABLE t (\n  a INT,\n  b INT CHECK (b IS NOT NULL),\n  PRIMARY KEY (a, b)\n);\n",
                           R"j({"name": "t", )j" + columns + R"j(, "checks": [{"expression": "b IS NOT NULL", "column": "b"}],
                               "indexes": [{"kind": "primary", "columns": ["a"]}]})j");
  EXPECT_EQ("CREATE TABLE t (\n  a INT,\n  b INT NOT NULL CHECK (b IS NOT NULL),\n  PRIMARY KEY (a)\n);\n", text(r4, ""));
}

TEST(Schema_edit, replace_table_renames_in_expressions) {
  // A rename renames the column in the table's CHECKs, generated columns and
  // defaults, in the script as MariaDB does on the server: they stay.
  const std::string script =
      "CREATE TABLE t (\n  a INT CHECK (a > 0),\n  n INT,\n  g INT AS (a + 1),\n  d INT DEFAULT (a * 2),\n"
      "  CONSTRAINT `a` CHECK (`a` < 100 AND n <> 'a'),\n  CHECK (n > a)\n);\n";
  const auto r = ok(edit(script, {}, request("", replace_table(R"j({"name": "t",
      "columns": [{"name": "b", "type": "INT"}, {"name": "n", "type": "INT"}, {"name": "g", "type": "INT", "generated": "b + 1"},
                  {"name": "d", "type": "INT", "default": "(b * 2)"}],
      "checks": [{"expression": "b > 0", "column": "b"}, {"name": "a", "expression": "`b` < 100 AND n <> 'a'"}, {"expression": "n > b"}]})j",
                                                           R"({"a": "b"})"))));
  EXPECT_EQ("CREATE TABLE t (\n  b INT CHECK (b > 0),\n  n INT,\n  g INT AS (b + 1),\n  d INT DEFAULT (b * 2),\n"
            "  CONSTRAINT `a` CHECK (`b` < 100 AND n <> 'a'),\n  CHECK (n > b)\n);\n",
            text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `a` TO `b`"}, migration(r));
  EXPECT_TRUE(r.notes.empty());
  // A renamed column whose expression names another renamed one: both
  // plain renames, in whichever order.
  const auto r2 = ok(edit("CREATE TABLE t (a INT, c INT AS (a + 1));\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "b", "type": "INT"},
                              {"name": "d", "type": "INT", "generated": "b + 1"}]})j", R"({"c": "d", "a": "b"})"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `c` TO `d`, RENAME COLUMN `a` TO `b`"}, migration(r2));
  // A column changed before the one it names is renamed (by its CHANGE
  // COLUMN): written with the name the server has then.
  const auto r3 = ok(edit("CREATE TABLE t (g INT AS (a + 1), a INT);\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "g", "type": "BIGINT", "generated": "b + 1"},
                              {"name": "b", "type": "BIGINT"}]})j", R"({"a": "b"})"))));
  EXPECT_EQ("CREATE TABLE t (g BIGINT AS (b + 1), b BIGINT);\n", text(r3, ""));
  EXPECT_EQ((std::vector<std::string>{"ALTER TABLE `t` MODIFY COLUMN `g` BIGINT AS (a + 1)",
                                      "ALTER TABLE `t` CHANGE COLUMN `a` `b` BIGINT"}),
            migration(r3));
  // An unnamed CHECK that changes, naming a column renamed later: dropped as written.
  const auto r4 = ok(edit("CREATE TABLE t (a INT, n INT, CHECK (n > a));\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "b", "type": "BIGINT"}, {"name": "n", "type": "INT"}],
                              "checks": [{"expression": "n < b"}]})j", R"({"a": "b"})"))));
  EXPECT_EQ("CREATE TABLE t (b BIGINT, n INT, CONSTRAINT chk_t CHECK (n < b));\n", text(r4, ""));
  // PARTITION BY KEY names the column too; a function of its name does not.
  const auto r5 = ok(edit("CREATE TABLE t (year INT, d DATE, g INT AS (year(d))) PARTITION BY KEY (year);\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "yr", "type": "INT"}, {"name": "d", "type": "DATE"},
                              {"name": "g", "type": "INT", "generated": "year(d)"}], "partitioning": "PARTITION BY KEY (yr)"})j",
                                                    R"({"year": "yr"})"))));
  EXPECT_EQ("CREATE TABLE t (yr INT, d DATE, g INT AS (year(d))) PARTITION BY KEY (yr);\n", text(r5, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `year` TO `yr`"}, migration(r5));
  // A keyword spelled like a renamed column (INTERVAL 1 YEAR) is no
  // reference to it: not written under its name now, not a change.
  const auto r6 = ok(edit("CREATE TABLE t (yr INT, n INT);\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "d", "type": "DATE", "default": "(CURRENT_DATE + INTERVAL 1 YEAR)"},
                              {"name": "year", "type": "BIGINT"}, {"name": "n", "type": "INT"}]})j", R"({"yr": "year"})"))));
  EXPECT_EQ("CREATE TABLE t (d DATE DEFAULT (CURRENT_DATE + INTERVAL 1 YEAR), year BIGINT, n INT);\n", text(r6, ""));
  const auto r7 = ok(edit("CREATE TABLE t (year INT, d0 DATE, d DATE AS (d0 + INTERVAL 1 YEAR) STORED);\n", {},
                          request("", replace_table(R"j({"name": "t", "columns": [{"name": "yr", "type": "INT"}, {"name": "d0", "type": "DATE"},
                              {"name": "d", "type": "DATE", "generated": "d0 + INTERVAL 1 YEAR", "generated_storage": "STORED"}]})j", R"({"year": "yr"})"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `year` TO `yr`"}, migration(r7));
}

TEST(Schema_edit, replace_table_renames_qualified_names_in_checks) {
  // `t`.`a` in a CHECK is the column too: the check stays.
  const auto r = ok(edit("CREATE TABLE t (a INT, n INT, CHECK (`t`.`a` > n));\n", {},
                         request("", replace_table(R"j({"name": "t", "columns": [{"name": "b", "type": "INT"}, {"name": "n", "type": "INT"}],
                             "checks": [{"expression": "`t`.`b` > n"}]})j", R"({"a": "b"})"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` RENAME COLUMN `a` TO `b`"}, migration(r));
}

TEST(Schema_edit, replace_table_check_names_avoid_column_checks) {
  // The server names a column's CHECK after its column.
  const auto r = ok(edit("CREATE TABLE t (\n  a INT,\n  chk_t INT CHECK (chk_t > 0)\n);\n", {},
                         request("", replace_table(R"j({"name": "t", "columns": [{"name": "a", "type": "INT"}, {"name": "chk_t", "type": "INT"}],
                             "checks": [{"expression": "chk_t > 0", "column": "chk_t"}, {"expression": "a > 1"}]})j"))));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` ADD CONSTRAINT `chk_t_2` CHECK (a > 1)"}, migration(r));
}

TEST(Schema_edit, replace_table_options) {
  // The AUTO_INCREMENT counter stays; another option left out goes, with
  // no statement to take the server back to its default.
  const std::string script = "CREATE TABLE t (a INT) ENGINE=InnoDB AUTO_INCREMENT=100 ROW_FORMAT=DYNAMIC;\n";
  const auto r = ok(edit(script, {}, request("", replace_table(R"j({"name": "t", "columns": [{"name": "a", "type": "INT"}],
      "options": {"engine": "InnoDB", "comment": "x"}})j"))));
  EXPECT_EQ("CREATE TABLE t (a INT) ENGINE=InnoDB AUTO_INCREMENT=100 COMMENT='x';\n", text(r, ""));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `t` COMMENT='x'"}, migration(r));
  EXPECT_EQ(std::vector<std::string>{"no-migration"}, note_kinds(r));
}

TEST(Schema_edit, replace_table_with_merge_alters_and_other_edits) {
  // Its statements merged keep their clauses when merge_alters merges
  // again; an edit after it sees the table it left.
  const std::string sent = orders_with(R"({"name": "note", "type": "TEXT"})",
                                       R"({"name": "note", "type": "TEXT"}, {"name": "x", "type": "INT"}, {"name": "y", "type": "INT"})");
  const std::string req = R"({"format": 1, "schema": "shop", "merge_alters": true, "edits": [)" + replace_table(sent) +
                          R"(, {"op": "add_column", "table": "orders", "column": {"name": "z", "type": "INT"}}]})";
  const auto r = ok(edit(k_shop, {}, req));
  ASSERT_EQ(1u, r.migration.size());
  EXPECT_EQ("ALTER TABLE `orders` ADD COLUMN `x` INT AFTER `note`, ADD COLUMN `y` INT AFTER `x`, ADD COLUMN `z` INT",
            r.migration[0].sql);
  ASSERT_EQ(3u, r.migration[0].clauses.size());
  EXPECT_EQ(0u, r.migration[0].clauses[1].edit);
  EXPECT_EQ(1u, r.migration[0].clauses[2].edit);
}

}  // namespace mdbls

// ---------------------------------------------------------------------------
// Referenced schemas

namespace mdbls {
namespace {

// A project schema with a foreign key into a schema it does not create.
const std::string k_xfk =
    "CREATE DATABASE IF NOT EXISTS shop;\n"
    "USE shop;\n"
    "CREATE TABLE customer (\n"
    "  id INT NOT NULL PRIMARY KEY,\n"
    "  film_id SMALLINT UNSIGNED,\n"
    "  CONSTRAINT fk_ref FOREIGN KEY (film_id) REFERENCES sakila.film (film_id)\n"
    ");\n"
    "CREATE TABLE ordr (id INT NOT NULL PRIMARY KEY, film_id SMALLINT UNSIGNED);\n";

// sakila as msm's snapshot holds it: members edit does not read included.
const std::string k_sakila = R"j({"name": "sakila", "origin": "dependency", "project": "/p/sakila", "source_hash": "abc",
    "files": ["sakila_next.sql"], "current": true, "error": null, "declared": true,
    "range": {"start": {"line": 0, "character": 0}, "end": {"line": 9, "character": 0}},
    "views": [{"name": "film_list", "columns": ["title"]}], "sequences": [{"name": "s1"}], "routines": [{"name": "p", "kind": "procedure"}],
    "tables": [
      {"name": "Film", "columns": [{"name": "film_id", "type": "SMALLINT UNSIGNED", "range": null}, {"name": "title", "type": "VARCHAR(128)"}],
       "indexes": [{"kind": "primary", "columns": ["film_id"]}],
       "foreign_keys": [{"name": "fk_ordr_film", "columns": ["language_id"], "references": {"table": "language", "columns": ["language_id"]}}]},
      {"name": "language", "columns": [{"name": "language_id"}, {"name": "name"}]}]})j";

std::string xfk_request(const std::string &edits, const std::string &referenced = "[" + k_sakila + "]") {
  std::string r = request("shop", edits);
  r.insert(1, "\"referenced_schemas\": " + referenced + ", ");
  return r;
}

std::string refused(const std::variant<Edit_result, Edit_error> &r) {
  const Edit_error e = failed(r);
  return e.kind + ": " + e.message;
}

const std::string k_fk_to_film =
    R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_ordr_film", "columns": ["film_id"],
        "references": {"schema": "sakila", "table": "film", "columns": ["film_id"]}}})j";

TEST(Schema_edit_referenced, without_them_a_foreign_key_into_another_schema_is_refused) {
  EXPECT_EQ("unknown-object: there is no table `film` to reference", refused(edit(k_xfk, {}, request("shop", k_fk_to_film))));
}

TEST(Schema_edit_referenced, add_foreign_key_named) {
  // e1; the name of a foreign key in sakila does not count in shop.
  const auto r = ok(edit(k_xfk, {}, xfk_request(k_fk_to_film)));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `ordr` ADD CONSTRAINT `fk_ordr_film` FOREIGN KEY (`film_id`) REFERENCES `sakila`.`Film` (`film_id`)"},
            migration(r));
  const Table *t = table(r, "shop", "ordr");
  ASSERT_NE(nullptr, t);
  ASSERT_EQ(1u, t->foreign_keys.size());
  EXPECT_EQ("sakila", t->foreign_keys[0].ref_schema);
  // Nothing of sakila came into the outline.
  EXPECT_EQ(nullptr, r.outline.catalog.find("sakila"));
}

TEST(Schema_edit_referenced, add_foreign_key_unnamed_in_the_declared_spelling) {
  // e2: named after the referenced table as declared.
  const auto r = ok(edit(k_xfk, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": null,
      "columns": ["film_id"], "references": {"schema": "SAKILA", "table": "FILM", "columns": ["film_id"]}}})j")));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `ordr` ADD CONSTRAINT `fk_ordr_Film` FOREIGN KEY (`film_id`) REFERENCES `sakila`.`Film` (`film_id`)"},
            migration(r));
  EXPECT_NE(std::string::npos, text(r, "").find("REFERENCES sakila.Film (film_id)")) << text(r, "");
}

TEST(Schema_edit_referenced, add_table_with_one) {
  // e3
  const auto r = ok(edit(k_xfk, {}, xfk_request(R"j({"op": "add_table", "table": {"name": "rental2",
      "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "film_id", "type": "SMALLINT UNSIGNED"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}],
      "foreign_keys": [{"name": "fk_r2", "columns": ["film_id"], "references": {"schema": "sakila", "table": "film", "columns": ["film_id"]}}]}})j")));
  EXPECT_NE(std::string::npos, text(r, "").find("CONSTRAINT fk_r2 FOREIGN KEY (film_id) REFERENCES sakila.Film (film_id)"))
      << text(r, "");
}

TEST(Schema_edit_referenced, replace_table_changing_the_target) {
  // e4: the foreign key goes to sakila.language.
  const auto r = ok(edit(k_xfk, {}, xfk_request(R"j({"op": "replace_table", "table": {"name": "customer",
      "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "film_id", "type": "SMALLINT UNSIGNED"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}],
      "foreign_keys": [{"name": "fk_ref", "columns": ["film_id"], "references": {"schema": "sakila", "table": "language", "columns": ["language_id"]}}]}})j")));
  const std::string sql = migration(r).empty() ? "" : migration(r).back();
  EXPECT_NE(std::string::npos, sql.find("REFERENCES `sakila`.`language` (`language_id`)")) << sql;
  EXPECT_NE(std::string::npos, text(r, "").find("REFERENCES sakila.language (language_id)")) << text(r, "");
}

TEST(Schema_edit_referenced, edits_that_keep_or_drop_one) {
  // e5, e7, e8, e9 with the referenced schemas given.
  ok(edit(k_xfk, {}, xfk_request(R"j({"op": "drop_foreign_key", "table": "customer", "name": "fk_ref"})j")));
  ok(edit(k_xfk, {}, xfk_request(R"j({"op": "replace_table", "table": {"name": "customer",
      "columns": [{"name": "id", "type": "INT", "nullable": false}, {"name": "film_id", "type": "SMALLINT UNSIGNED"}, {"name": "note", "type": "VARCHAR(20)"}],
      "indexes": [{"kind": "primary", "columns": ["id"]}],
      "foreign_keys": [{"name": "fk_ref", "columns": ["film_id"], "references": {"schema": "sakila", "table": "film", "columns": ["film_id"]}}]}})j")));
  ok(edit(k_xfk, {}, xfk_request(R"j({"op": "add_column", "table": "customer", "column": {"name": "note", "type": "VARCHAR(20)"}})j")));
  ok(edit(k_xfk, {}, xfk_request(R"j({"op": "rename_column", "table": "customer", "column": "film_id", "new_name": "movie_id"})j")));
}

TEST(Schema_edit_referenced, lookups_that_fail) {
  // e6: an unqualified target is the request's schema only.
  EXPECT_EQ("unknown-object: there is no table `film` to reference",
            refused(edit(k_xfk, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_x",
                "columns": ["film_id"], "references": {"schema": null, "table": "film", "columns": ["film_id"]}}})j"))));
  EXPECT_EQ("unknown-object: there is no table `nosuch` to reference",
            refused(edit(k_xfk, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_x",
                "columns": ["film_id"], "references": {"schema": "sakila", "table": "nosuch", "columns": ["film_id"]}}})j"))));
  EXPECT_EQ("unknown-object: table `Film` has no column `nope` to reference",
            refused(edit(k_xfk, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_x",
                "columns": ["film_id"], "references": {"schema": "sakila", "table": "film", "columns": ["nope"]}}})j"))));
  EXPECT_EQ("unknown-object: there is no table `film` to reference",
            refused(edit(k_xfk, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_x",
                "columns": ["film_id"], "references": {"schema": "other", "table": "film", "columns": ["film_id"]}}})j"))));
}

TEST(Schema_edit_referenced, a_table_of_the_script_comes_first) {
  // The script's sakila.film has no column `title`; the declared one has.
  const std::string script = k_xfk + "CREATE TABLE sakila.film (film_id SMALLINT UNSIGNED NOT NULL PRIMARY KEY);\n";
  EXPECT_EQ("unknown-object: table `film` has no column `title` to reference",
            refused(edit(script, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_x",
                "columns": ["film_id"], "references": {"schema": "sakila", "table": "film", "columns": ["title"]}}})j"))));
  // Written as the script spells it.
  const auto r = ok(edit(script, {}, xfk_request(k_fk_to_film)));
  EXPECT_NE(std::string::npos, migration(r).back().find("REFERENCES `sakila`.`film` (`film_id`)")) << migration(r).back();
  // A table the script does not create in that schema is still found.
  ok(edit(script, {}, xfk_request(R"j({"op": "add_foreign_key", "table": "ordr", "foreign_key": {"name": "fk_l",
      "columns": ["film_id"], "references": {"schema": "sakila", "table": "language", "columns": ["language_id"]}}})j")));
}

TEST(Schema_edit_referenced, a_table_of_the_same_name_in_the_script_is_not_the_target) {
  // shop.film's film_id is not what customer's foreign key into sakila.film uses.
  const std::string script = k_xfk + "CREATE TABLE film (id INT NOT NULL PRIMARY KEY, film_id SMALLINT UNSIGNED);\n";
  const auto r = ok(edit(script, {}, xfk_request(R"j({"op": "drop_column", "table": "film", "column": "film_id"})j")));
  EXPECT_EQ(std::vector<std::string>{"ALTER TABLE `film` DROP COLUMN `film_id`"}, migration(r));
}

TEST(Schema_edit_referenced, bad_requests) {
  const auto bad = [](const std::string &referenced) {
    return refused(edit(k_xfk, {}, xfk_request(k_fk_to_film, referenced)));
  };
  EXPECT_EQ("bad-request: \"referenced_schemas\" of the request is not an array", bad("{}"));
  EXPECT_EQ("bad-request: \"name\" of an entry of \"referenced_schemas\" is empty", bad(R"j([{"name": ""}])j"));
  EXPECT_EQ("bad-request: an entry of \"referenced_schemas\" has no \"name\"", bad(R"j([{"tables": []}])j"));
  EXPECT_EQ("bad-request: an entry of \"referenced_schemas\" is not an object", bad(R"j(["sakila"])j"));
  EXPECT_EQ("bad-request: referenced schema `Shop` is the request's own schema", bad(R"j([{"name": "Shop"}])j"));
  EXPECT_EQ("bad-request: \"referenced_schemas\" names `Sakila` twice", bad("[" + k_sakila + R"j(, {"name": "Sakila"}])j"));
  EXPECT_EQ("bad-request: \"tables\" of referenced schema `sakila` is not an array", bad(R"j([{"name": "sakila", "tables": {}}])j"));
  EXPECT_EQ("bad-request: a table of referenced schema `sakila` has no \"name\"", bad(R"j([{"name": "sakila", "tables": [{}]}])j"));
  EXPECT_EQ("bad-request: referenced schema `sakila` has two tables `FILM`",
            bad(R"j([{"name": "sakila", "tables": [{"name": "film"}, {"name": "FILM"}]}])j"));
  EXPECT_EQ("bad-request: a column of table `sakila`.`film` has no \"name\"",
            bad(R"j([{"name": "sakila", "tables": [{"name": "film", "columns": [{"type": "INT"}]}]}])j"));
  // null and [] are none.
  EXPECT_EQ("unknown-object: there is no table `film` to reference", bad("null"));
  EXPECT_EQ("unknown-object: there is no table `film` to reference", bad("[]"));
}

}  // namespace
}  // namespace mdbls

// ---------------------------------------------------------------------------
// A foreign key into another schema does not reference a script table of
// the same name

namespace mdbls {
namespace {

// shop.film keys into sakila.film, as customer does.
const std::string k_two_films =
    "USE shop;\n"
    "CREATE TABLE film (film_id SMALLINT UNSIGNED NOT NULL PRIMARY KEY, lang_id SMALLINT UNSIGNED,\n"
    "  KEY ix_lang (lang_id),\n"
    "  CONSTRAINT fk_fs FOREIGN KEY (film_id) REFERENCES sakila.film (film_id));\n"
    "CREATE TABLE customer (id INT PRIMARY KEY, film_id SMALLINT UNSIGNED,\n"
    "  CONSTRAINT fk_cust FOREIGN KEY (film_id) REFERENCES sakila.film (film_id));\n";

// A statement of the migration names `what`.
bool migrates(const Edit_result &r, const std::string &what) {
  for (const auto &m : r.migration) {
    if (m.sql.find(what) != std::string::npos) return true;
  }
  return false;
}

TEST(Schema_edit_other_schema, rename_column_keeps_the_referenced_columns) {
  // fk_fs's own column is renamed, the sakila.film column it references is
  // not; customer's key is not touched.
  const auto r = ok(edit(k_two_films, {}, xfk_request(R"j({"op": "rename_column", "table": "film", "column": "film_id", "new_name": "movie_id"})j")));
  EXPECT_NE(std::string::npos, text(r, "").find("FOREIGN KEY (movie_id) REFERENCES sakila.film (film_id)")) << text(r, "");
  EXPECT_NE(std::string::npos, text(r, "").find("CONSTRAINT fk_cust FOREIGN KEY (film_id) REFERENCES sakila.film (film_id)")) << text(r, "");
  EXPECT_FALSE(migrates(r, "fk_cust"));
}

TEST(Schema_edit_other_schema, modify_column_keeps_the_referenced_columns) {
  const auto r = ok(edit(k_two_films, {}, xfk_request(R"j({"op": "modify_column", "table": "film", "column": "film_id",
      "new_column": {"name": "movie_id", "type": "SMALLINT UNSIGNED", "nullable": false}})j")));
  EXPECT_TRUE(migrates(r, "ADD CONSTRAINT `fk_fs` FOREIGN KEY (`movie_id`) REFERENCES `sakila`.`film` (`film_id`)"))
      << ::testing::PrintToString(migration(r));
  EXPECT_FALSE(migrates(r, "fk_cust"));
}

TEST(Schema_edit_other_schema, replace_table_keeps_the_referenced_columns) {
  const auto r = ok(edit(k_two_films, {}, xfk_request(replace_table(R"j({"name": "film",
      "columns": [{"name": "movie_id", "type": "SMALLINT UNSIGNED", "nullable": false}, {"name": "lang_id", "type": "SMALLINT UNSIGNED"}],
      "indexes": [{"kind": "primary", "columns": ["movie_id"]}, {"name": "ix_lang", "kind": "index", "columns": ["lang_id"]}],
      "foreign_keys": [{"name": "fk_fs", "columns": ["movie_id"], "references": {"schema": "sakila", "table": "film", "columns": ["film_id"]}}]})j",
      R"j({"film_id": "movie_id"})j"))));
  EXPECT_NE(std::string::npos, text(r, "").find("REFERENCES sakila.film (film_id)")) << text(r, "");
  EXPECT_FALSE(migrates(r, "fk_cust"));
}

TEST(Schema_edit_other_schema, drop_index_rename_and_drop_table) {
  // customer's key needs no index of shop.film.
  const std::string script =
      "USE shop;\n"
      "CREATE TABLE film (id INT PRIMARY KEY, film_id SMALLINT UNSIGNED, KEY ix_film (film_id));\n"
      "CREATE TABLE customer (id INT PRIMARY KEY, film_id SMALLINT UNSIGNED,\n"
      "  CONSTRAINT fk_cust FOREIGN KEY (film_id) REFERENCES sakila.film (film_id));\n";
  ok(edit(script, {}, xfk_request(R"j({"op": "drop_index", "table": "film", "name": "ix_film"})j")));
  // Nor does renaming or dropping shop.film touch it.
  const auto renamed = ok(edit(script, {}, xfk_request(R"j({"op": "rename_table", "table": "film", "new_name": "movie"})j")));
  EXPECT_NE(std::string::npos, text(renamed, "").find("REFERENCES sakila.film (film_id)")) << text(renamed, "");
  ok(edit(script, {}, xfk_request(R"j({"op": "drop_table", "table": "film"})j")));
  // Without the referenced schemas too: the key is only read, not checked.
  ok(edit(script, {}, request("shop", R"j({"op": "drop_index", "table": "film", "name": "ix_film"})j")));
}

TEST(Schema_edit_other_schema, a_qualified_key_to_a_later_table_goes_after_it) {
  // shop.b is created after a: the key is an ALTER TABLE after b, as an
  // unqualified one is.
  const std::string script = "USE shop;\nCREATE TABLE a (id INT PRIMARY KEY, b_id INT);\nCREATE TABLE b (id INT PRIMARY KEY);\n";
  const auto r = ok(edit(script, {}, request("shop", R"j({"op": "add_foreign_key", "table": "a", "foreign_key": {"name": "fk_ab",
      "columns": ["b_id"], "references": {"schema": "shop", "table": "b", "columns": ["id"]}}})j")));
  const std::string t = text(r, "");
  const size_t alter = t.find("ALTER TABLE a ADD CONSTRAINT fk_ab");
  ASSERT_NE(std::string::npos, alter) << t;
  EXPECT_LT(t.find("CREATE TABLE b"), alter) << t;
}


// ---------------------------------------------------------------------------
// edit --fold (fold_migration)

using Sqls = std::vector<std::string>;
using Froms = std::vector<std::vector<size_t>>;

// The answer's rules: every input once, `from` ascending, each statement at
// its first input's place, a statement of one input that input's text.
void expect_well_formed(const Sqls &in, const Fold_result &r) {
  std::vector<int> seen(in.size(), 0);
  size_t last = 0;
  for (size_t k = 0; k < r.statements.size(); ++k) {
    const auto &s = r.statements[k];
    ASSERT_FALSE(s.from.empty());
    EXPECT_TRUE(std::is_sorted(s.from.begin(), s.from.end()));
    if (k > 0) {
      EXPECT_LT(last, s.from[0]);
    }
    last = s.from[0];
    for (const size_t i : s.from) ++seen.at(i);
    if (s.from.size() == 1) {
      EXPECT_EQ(in[s.from[0]], s.sql);
    }
  }
  for (const size_t i : r.removed) ++seen.at(i);
  for (size_t i = 0; i < in.size(); ++i) EXPECT_EQ(1, seen[i]) << "input " << i;
}

Fold_result fold(const Sqls &in, const std::string &schema = "") {
  Parser_cache cache;
  const Fold_result r = fold_migration({schema, in}, cache);
  expect_well_formed(in, r);
  // Folding the answer again changes nothing.
  Sqls out;
  for (const auto &s : r.statements) out.push_back(s.sql);
  const Fold_result again = fold_migration({schema, out}, cache);
  EXPECT_TRUE(again.removed.empty());
  Sqls twice;
  for (const auto &s : again.statements) twice.push_back(s.sql);
  EXPECT_EQ(out, twice);
  return r;
}

Sqls sqls(const Fold_result &r) {
  Sqls out;
  for (const auto &s : r.statements) out.push_back(s.sql);
  return out;
}

Froms froms(const Fold_result &r) {
  Froms out;
  for (const auto &s : r.statements) out.push_back(s.from);
  return out;
}

// The clause `clause` of the last input does not fold: it is in a
// statement still, with no input removed.
void expect_not_folded(const Sqls &in, const std::string &clause) {
  const auto r = fold(in);
  EXPECT_TRUE(r.removed.empty());
  EXPECT_TRUE(std::any_of(r.statements.begin(), r.statements.end(), [&](const Folded_statement &s) {
    return s.sql.find(clause) != std::string::npos && s.from.back() == in.size() - 1;
  })) << ::testing::PrintToString(sqls(r));
  EXPECT_NE(1u, r.statements.size()) << ::testing::PrintToString(sqls(r));
}

// The inputs come back as they are.
void expect_kept(const Sqls &in, const std::string &schema = "") {
  const auto r = fold(in, schema);
  EXPECT_EQ(in, sqls(r));
  EXPECT_TRUE(r.removed.empty());
}

TEST(Fold_migration, grammar_symbols) { EXPECT_EQ(std::vector<std::string>{}, fold_missing_grammar_symbols()); }

TEST(Fold_migration, request) {
  const auto r = parse_fold_request(R"j({"format": 1, "schema": "notes", "statements": [{"sql": "SELECT 1"}]})j");
  ASSERT_TRUE(std::holds_alternative<Fold_request>(r));
  EXPECT_EQ("notes", std::get<Fold_request>(r).schema);
  EXPECT_EQ(Sqls{"SELECT 1"}, std::get<Fold_request>(r).statements);
  for (const char *bad : {"[]", R"j({"format": 2, "statements": []})j", R"j({"format": 1})j",
                          R"j({"format": 1, "statements": [{"sql": 1}]})j",
                          R"j({"format": 1, "statements": [{"sql": "x", "comment": "y"}]})j",
                          R"j({"format": 1, "statements": [], "edits": []})j",
                          R"j({"format": 1, "schema": 1, "statements": []})j"}) {
    const auto e = parse_fold_request(bad);
    ASSERT_TRUE(std::holds_alternative<Edit_error>(e)) << bad;
    EXPECT_EQ("bad-request", std::get<Edit_error>(e).kind);
    EXPECT_EQ(std::string::npos, fold_error_json(std::get<Edit_error>(e)).find("\"edit\""));
  }
  EXPECT_TRUE(fold({}).statements.empty());
}

TEST(Fold_migration, an_add_takes_a_later_modify) {
  const auto r = fold({"ALTER TABLE `note` ADD COLUMN `description` longtext AFTER `updated_at`",
                       "ALTER TABLE `note` MODIFY COLUMN `description` mediumtext"});
  EXPECT_EQ(Sqls{"ALTER TABLE `note` ADD COLUMN `description` mediumtext AFTER `updated_at`"}, sqls(r));
  EXPECT_EQ((Froms{{0, 1}}), froms(r));
  ASSERT_TRUE(r.statements[0].tagged);
  EXPECT_EQ(Migration_action::add, r.statements[0].tag.action);
  EXPECT_EQ(Migration_object::column, r.statements[0].tag.object);
  EXPECT_EQ("description", r.statements[0].tag.name);
  EXPECT_EQ("note", r.statements[0].tag.table);
  const std::string json = fold_result_json(r);
  EXPECT_EQ(R"j({"format":1,"statements":[{"sql":"ALTER TABLE `note` ADD COLUMN `description` mediumtext AFTER `updated_at`","from":[0,1],"action":"add","object":"column","name":"description","table":"note"}],"removed":[]})j",
            json);
  // The later place wins; a CHANGE renames the new column.
  EXPECT_EQ(Sqls{"ALTER TABLE `t` ADD COLUMN `d` int FIRST"},
            sqls(fold({"ALTER TABLE `t` ADD COLUMN `c` int AFTER `a`", "ALTER TABLE `t` CHANGE `c` `d` int FIRST"})));
}

TEST(Fold_migration, an_add_folds_only_when_the_rows_get_the_same_value) {
  // NULL either way, or one default of one type.
  EXPECT_EQ(1u, fold({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t MODIFY c bigint DEFAULT NULL"}).statements.size());
  EXPECT_EQ(Sqls{"ALTER TABLE `t` ADD COLUMN c int NOT NULL DEFAULT 1 COMMENT 'x'"},
            sqls(fold({"ALTER TABLE t ADD COLUMN c int NOT NULL DEFAULT 1",
                       "ALTER TABLE t MODIFY c int NOT NULL DEFAULT 1 COMMENT 'x'"})));
  EXPECT_EQ(1u, fold({"ALTER TABLE t ADD COLUMN c int NOT NULL", "ALTER TABLE t MODIFY c int NOT NULL COMMENT 'x'"})
                    .statements.size());
  // Rows would get another value.
  expect_kept({"ALTER TABLE t ADD COLUMN c int NOT NULL DEFAULT 1", "ALTER TABLE t MODIFY c int NOT NULL DEFAULT 2"});
  expect_kept({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t MODIFY c int NOT NULL DEFAULT 0"});
  expect_kept({"ALTER TABLE t ADD COLUMN c int NOT NULL DEFAULT 1", "ALTER TABLE t MODIFY c decimal(5,2) NOT NULL DEFAULT 1"});
  expect_kept({"ALTER TABLE t ADD COLUMN c timestamp", "ALTER TABLE t MODIFY c timestamp NULL"});
  EXPECT_EQ(1u, fold({"ALTER TABLE t ADD COLUMN c timestamp", "ALTER TABLE t MODIFY c timestamp COMMENT 'x'"})
                    .statements.size());
  // Generated, AUTO_INCREMENT, a sequence.
  expect_kept({"ALTER TABLE t ADD COLUMN c int AS (a + 1)", "ALTER TABLE t MODIFY c int AS (a + 2)"});
  expect_kept({"ALTER TABLE t ADD COLUMN c int NOT NULL AUTO_INCREMENT", "ALTER TABLE t MODIFY c bigint NOT NULL AUTO_INCREMENT"});
  expect_kept({"ALTER TABLE t ADD COLUMN c int DEFAULT (NEXTVAL(s))", "ALTER TABLE t MODIFY c int DEFAULT (NEXTVAL(s)) COMMENT 'x'"});
}

TEST(Fold_migration, a_place_moves_up_only_where_no_other_column_is_placed) {
  // As written u, e, d; d placed again after u would give u, d, e.
  expect_not_folded({"ALTER TABLE t ADD COLUMN d int AFTER u", "ALTER TABLE t ADD COLUMN e int AFTER u",
                     "ALTER TABLE t MODIFY d int AFTER u"},
                    "MODIFY d int AFTER u");
  // Without a place of its own the column stays where the ADD put it.
  EXPECT_EQ(Sqls{"ALTER TABLE `t` ADD COLUMN d bigint AFTER u, ADD COLUMN e int AFTER u"},
            sqls(fold({"ALTER TABLE t ADD COLUMN d int AFTER u", "ALTER TABLE t ADD COLUMN e int AFTER u",
                       "ALTER TABLE t MODIFY d bigint"})));
  // AFTER a column added in between.
  expect_not_folded({"ALTER TABLE t ADD COLUMN d int", "ALTER TABLE t ADD COLUMN e int", "ALTER TABLE t MODIFY d int AFTER e"},
                    "MODIFY d int AFTER e");
  // The ADD keeps its place: what happens to its own anchor later does
  // not matter.
  EXPECT_EQ((Sqls{"ALTER TABLE `t` ADD COLUMN d bigint AFTER u", "ALTER TABLE t DROP COLUMN u"}),
            sqls(fold({"ALTER TABLE t ADD COLUMN d int AFTER u", "ALTER TABLE t DROP COLUMN u",
                       "ALTER TABLE t MODIFY d bigint"})));
}

TEST(Fold_migration, a_modify_takes_a_later_one) {
  EXPECT_EQ(Sqls{"ALTER TABLE `t` MODIFY COLUMN c varchar(40)"},
            sqls(fold({"ALTER TABLE t MODIFY c varchar(5)", "ALTER TABLE t MODIFY c varchar(40)"})));
  // A narrowing, then a widening: the last one, always (the documented
  // difference).
  EXPECT_EQ(Sqls{"ALTER TABLE `t` MODIFY COLUMN c decimal(10,2)"},
            sqls(fold({"ALTER TABLE t MODIFY c int", "ALTER TABLE t MODIFY c decimal(10,2)"})));
  // A CHANGE from the first name to the last.
  EXPECT_EQ(Sqls{"ALTER TABLE `t` CHANGE COLUMN `a` c bigint"},
            sqls(fold({"ALTER TABLE t CHANGE `a` b int", "ALTER TABLE t CHANGE b c bigint"})));
  EXPECT_EQ(Sqls{"ALTER TABLE `t` CHANGE COLUMN a b bigint AFTER x"},
            sqls(fold({"ALTER TABLE t CHANGE a b int AFTER x", "ALTER TABLE t MODIFY b bigint"})));
  EXPECT_EQ(Sqls{"ALTER TABLE `t` CHANGE COLUMN a b bigint"},
            sqls(fold({"ALTER TABLE t MODIFY a int", "ALTER TABLE t CHANGE a b bigint"})));
  // Back to the first name: a MODIFY.
  EXPECT_EQ(Sqls{"ALTER TABLE `t` MODIFY COLUMN a bigint"},
            sqls(fold({"ALTER TABLE t CHANGE a b int", "ALTER TABLE t CHANGE b a bigint"})));
  const auto r = fold({"ALTER TABLE t CHANGE a b int", "ALTER TABLE t MODIFY b bigint"});
  EXPECT_EQ(Migration_action::alter, r.statements[0].tag.action);
  EXPECT_EQ("a", r.statements[0].tag.name);
  EXPECT_EQ("b", r.statements[0].tag.new_name);
  // A RENAME COLUMN is not a definition to fold into.
  expect_not_folded({"ALTER TABLE t RENAME COLUMN a TO b", "ALTER TABLE t ADD INDEX ia (a2)", "ALTER TABLE t MODIFY b bigint"},
                    "MODIFY b bigint");
}

TEST(Fold_migration, an_add_and_a_drop_fold_to_nothing) {
  auto r = fold({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t DROP COLUMN c"});
  EXPECT_TRUE(r.statements.empty());
  EXPECT_EQ((std::vector<size_t>{0, 1}), r.removed);
  r = fold({"ALTER TABLE t ADD INDEX ix (a)", "ALTER TABLE t DROP INDEX ix"});
  EXPECT_EQ((std::vector<size_t>{0, 1}), r.removed);
  r = fold({"ALTER TABLE t ADD CONSTRAINT ck CHECK (a > 0)", "ALTER TABLE t DROP CONSTRAINT ck"});
  EXPECT_EQ((std::vector<size_t>{0, 1}), r.removed);
  // A check in between needs no index.
  r = fold({"ALTER TABLE t ADD INDEX ix (a)", "ALTER TABLE t ADD CONSTRAINT ck CHECK (a > 0)", "ALTER TABLE t DROP INDEX ix"});
  EXPECT_EQ(Sqls{"ALTER TABLE t ADD CONSTRAINT ck CHECK (a > 0)"}, sqls(r));
  EXPECT_EQ((std::vector<size_t>{0, 2}), r.removed);
  // What is left of a statement stays.
  r = fold({"ALTER TABLE t ADD COLUMN c int, ADD COLUMN d int", "ALTER TABLE t DROP COLUMN c"});
  EXPECT_EQ(Sqls{"ALTER TABLE `t` ADD COLUMN d int"}, sqls(r));
  EXPECT_EQ((Froms{{0, 1}}), froms(r));
  // A foreign key leaves its index, a primary key its NOT NULL columns
  // (MariaDB 12.3): as written.
  expect_kept({"ALTER TABLE t ADD CONSTRAINT fk FOREIGN KEY (a) REFERENCES r (id)", "ALTER TABLE t DROP FOREIGN KEY fk"});
  expect_kept({"ALTER TABLE t ADD PRIMARY KEY (a)", "ALTER TABLE t DROP PRIMARY KEY"});
  // Something in between names it.
  expect_not_folded({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t ADD INDEX ic (c)", "ALTER TABLE t DROP COLUMN c"},
                    "DROP COLUMN c");
  expect_not_folded({"ALTER TABLE t ADD INDEX ix (a)", "ALTER TABLE t MODIFY a bigint", "ALTER TABLE t DROP INDEX ix"},
                    "DROP INDEX ix");
}

TEST(Fold_migration, alter_tables_of_a_table_merge) {
  const auto r = fold({"ALTER TABLE t ADD COLUMN a int", "ALTER TABLE u ADD COLUMN x int", "ALTER TABLE t ADD INDEX ia (a)"});
  EXPECT_EQ((Sqls{"ALTER TABLE `t` ADD COLUMN a int, ADD INDEX ia (a)", "ALTER TABLE u ADD COLUMN x int"}), sqls(r));
  EXPECT_EQ((Froms{{0, 2}, {1}}), froms(r));
  EXPECT_EQ(Migration_object::table, r.statements[0].tag.object);
  // A foreign key dropped and added again under its name: two statements.
  expect_kept({"ALTER TABLE t DROP FOREIGN KEY fk", "ALTER TABLE t ADD CONSTRAINT fk FOREIGN KEY (a) REFERENCES r (id)"});
}

TEST(Fold_migration, barriers) {
  const std::string add = "ALTER TABLE t ADD COLUMN c int";
  const std::string modify = "ALTER TABLE t MODIFY c bigint";
  for (const char *between : {"UPDATE t SET c = 1", "CREATE TABLE x (a int)", "DROP VIEW v", "RENAME TABLE x TO y",
                              "CREATE INDEX ic ON t (c)", "ALTER TABLE t ALTER COLUMN c SET DEFAULT 1",
                              "ALTER TABLE t ENGINE = InnoDB", "ALTER TABLE t ADD COLUMN z int, ALGORITHM = INSTANT",
                              "ALTER TABLE t CONVERT TO CHARACTER SET utf8mb4", "ALTER TABLE t FORCE",
                              "ALTER TABLE t RENAME TO t2", "ALTER TABLE x ADD CONSTRAINT fx FOREIGN KEY (a) REFERENCES t (c)",
                              "ALTER TABLE x DROP FOREIGN KEY fx", "this is no SQL"}) {
    SCOPED_TRACE(between);
    expect_kept({add, between, modify});
  }
  // An ALTER TABLE of an independent table is no barrier.
  EXPECT_EQ((Sqls{"ALTER TABLE `t` ADD COLUMN c bigint", "ALTER TABLE x ADD COLUMN z int"}),
            sqls(fold({add, "ALTER TABLE x ADD COLUMN z int", modify})));
  // Statements the fold does not read stay as written.
  expect_kept({"ALTER TABLE t ADD COLUMN IF NOT EXISTS c int", modify});
  expect_kept({"ALTER TABLE t ADD COLUMN (c int, d int)", modify});
  expect_kept({add, "ALTER TABLE t MODIFY IF EXISTS c bigint"});
  expect_kept({"ALTER TABLE t ADD COLUMN c int UNIQUE", modify});
  expect_kept({"ALTER TABLE t ADD COLUMN c int CHECK (c > 0)", modify});
  expect_kept({"ALTER ONLINE TABLE t ADD COLUMN c int", modify});
}

TEST(Fold_migration, schema_qualifiers) {
  const Sqls in = {"ALTER TABLE `notes`.`t` ADD COLUMN c int", "ALTER TABLE t MODIFY c bigint"};
  EXPECT_EQ(Sqls{"ALTER TABLE `t` ADD COLUMN c bigint"}, sqls(fold(in, "notes")));
  expect_kept(in, "other");
  expect_kept(in);
}

TEST(Fold_migration, what_lies_between_must_not_name_it) {
  expect_not_folded({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t ADD COLUMN d int DEFAULT (c + 1)",
                     "ALTER TABLE t MODIFY c bigint"},
                    "MODIFY c bigint");
  expect_not_folded({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t ADD COLUMN d int AFTER c",
                     "ALTER TABLE t MODIFY c bigint"},
                    "MODIFY c bigint");
  expect_not_folded({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t ADD CONSTRAINT k CHECK (`c` > 0)",
                     "ALTER TABLE t MODIFY c bigint"},
                    "MODIFY c bigint");
  // An expression naming other columns only.
  EXPECT_EQ((Sqls{"ALTER TABLE `t` ADD COLUMN c bigint, ADD CONSTRAINT k CHECK (a > 0)"}),
            sqls(fold({"ALTER TABLE t ADD COLUMN c int", "ALTER TABLE t ADD CONSTRAINT k CHECK (a > 0)",
                       "ALTER TABLE t MODIFY c bigint"})));
  // A definition naming a column added in between does not move up past it.
  expect_not_folded({"ALTER TABLE t MODIFY c int", "ALTER TABLE t ADD COLUMN d int", "ALTER TABLE t MODIFY c int AS (d) VIRTUAL"},
                    "MODIFY c int AS (d) VIRTUAL");
  // A rename's old name added again: the later MODIFY may not move up past
  // it, though the column it changes is another one.
  expect_not_folded({"ALTER TABLE t CHANGE a b int", "ALTER TABLE t ADD INDEX ia (a2), ADD COLUMN a int",
                     "ALTER TABLE t MODIFY b bigint"},
                    "MODIFY b bigint");
  // A definition with an expression moves up past nothing.
  expect_not_folded({"ALTER TABLE t MODIFY c int", "ALTER TABLE t ADD COLUMN d int", "ALTER TABLE t MODIFY c int DEFAULT (d)"},
                    "MODIFY c int DEFAULT (d)");
}

TEST(Fold_migration, a_statement_folds_whole_or_not_at_all) {
  // The DROP FOREIGN KEY cannot join the first statement: neither moves.
  expect_kept({"ALTER TABLE t ADD COLUMN c int, ADD CONSTRAINT fk FOREIGN KEY (a) REFERENCES r (id)",
               "ALTER TABLE t MODIFY c bigint, DROP FOREIGN KEY fk"});
  // What is left of an ADD and a DROP stays where its own statement is.
  expect_kept({"ALTER TABLE t ADD COLUMN x int", "ALTER TABLE u ADD COLUMN y int",
               "ALTER TABLE t DROP COLUMN x, ADD CONSTRAINT fk FOREIGN KEY (a) REFERENCES u (id)"});
}

// Random runs of the statements the table editor sends: the answer keeps
// its rules and folds again to itself.
TEST(Fold_migration, random_runs_keep_the_rules) {
  std::mt19937 rng(20261220);
  const std::vector<std::string> columns = {"a", "b", "c", "d"};
  const std::vector<std::string> defs = {"int", "bigint", "varchar(10)", "int NOT NULL DEFAULT 1", "text", "int AS (a + 1)"};
  auto pick = [&](const auto &v) { return v[rng() % v.size()]; };
  for (int run = 0; run < 400; ++run) {
    Sqls in;
    const int n = 2 + static_cast<int>(rng() % 7);
    for (int k = 0; k < n; ++k) {
      const std::string table = rng() % 4 == 0 ? "u" : "t";
      std::string clause;
      switch (rng() % 9) {
        case 0: clause = "ADD COLUMN " + pick(columns) + " " + pick(defs) + (rng() % 2 ? " AFTER " + pick(columns) : ""); break;
        case 1: clause = "MODIFY " + pick(columns) + " " + pick(defs) + (rng() % 3 == 0 ? " FIRST" : ""); break;
        case 2: clause = "CHANGE " + pick(columns) + " " + pick(columns) + " " + pick(defs); break;
        case 3: clause = "DROP COLUMN " + pick(columns); break;
        case 4: clause = "ADD INDEX i" + pick(columns) + " (" + pick(columns) + ")"; break;
        case 5: clause = "DROP INDEX i" + pick(columns); break;
        case 6: clause = "ADD CONSTRAINT f" + pick(columns) + " FOREIGN KEY (" + pick(columns) + ") REFERENCES " +
                         (table == "t" ? "u" : "t") + " (" + pick(columns) + ")"; break;
        case 7: clause = "DROP FOREIGN KEY f" + pick(columns); break;
        default: in.push_back("UPDATE " + table + " SET a = 1"); continue;
      }
      if (rng() % 3 == 0) clause += ", ADD COLUMN e" + std::to_string(k) + " int";
      in.push_back("ALTER TABLE " + table + " " + clause);
    }
    SCOPED_TRACE(::testing::PrintToString(in));
    fold(in);
    if (::testing::Test::HasFailure()) break;
  }
}

}  // namespace
}  // namespace mdbls
