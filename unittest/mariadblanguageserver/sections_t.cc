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

// MSM section banners in the outline (feature `sections`), by the grammar
// of msm_plugin's docs/script-format.md.

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "mdbls/line_map.h"
#include "mdbls/outline.h"
#include "mdbls/parser_pool.h"
#include "mdbls/source_include.h"
#include "mdbls/statement_index.h"
#include "test_util.h"

namespace mdbls {

namespace {

Parser_pool &pool() {
  static Parser_pool p(2);
  return p;
}

Outline outline_of(std::string_view sql) { return build_outline(sql, Statement_index::build(sql), pool()); }

// "<id> <title>|<banner line>|<body start>-<body end>" per section of one
// file, `sql`: lines 1-based and inclusive, as the shared fixtures write
// them (tests/fixtures/sections/README.md).  A line ends at "\n", "\r\n" or
// a lone "\r", in the banner grammar as in LSP positions.
std::vector<std::string> summary(std::string_view sql, const std::vector<Section> &sections) {
  const Line_map lines(sql);
  std::vector<std::string> out;
  for (size_t k = 0; k < sections.size(); ++k) {
    const Section &s = sections[k];
    const auto end = lines.position(sql, section_end(sections, k, sql.size()));
    const uint32_t body_end = end.character == 0 ? end.line : end.line + 1;  // the line before the next banner
    out.push_back(s.id + " " + s.title + "|" + std::to_string(lines.position(sql, s.begin).line + 1) + "|" +
                  std::to_string(lines.position(sql, s.body_begin).line + 1) + "-" + std::to_string(body_end));
  }
  return out;
}

std::vector<std::string> sections_of(std::string_view sql) { return summary(sql, outline_of(sql).sections); }

std::string banner(std::string_view id_and_title) {
  return "-- ####\n-- MSM Section " + std::string(id_and_title) + "\n-- ----\n-- About it.\n-- ####\n";
}

}  // namespace

// The template's shape: a license text, then banners with a rule line and
// a description; each section runs to the next banner, its body after the
// banner's last line.
TEST(Sections, template_banners) {
  const std::string sql =
      "-- Copyright\n"                                       // 0
      "\n"                                                   // 1
      "-- #############################################\n"   // 2
      "-- MSM Section 010: Server Variable Settings\n"       // 3
      "-- ---------------------------------------------\n"   // 4
      "-- Sets the server variables.\n"                      // 5
      "--\n"                                                 // 6
      "-- #############################################\n"   // 7
      "SET NAMES utf8mb4;\n"                                 // 8
      "\n"                                                   // 9
      "-- #############################################\n"   // 10
      "-- MSM Section 140: Non-idempotent Schema Objects\n"  // 11
      "-- #############################################\n"   // 12
      "CREATE TABLE t (a INT);\n";                           // 13
  const auto o = outline_of(sql);
  EXPECT_EQ((std::vector<std::string>{"010 Server Variable Settings|3|9-10",
                                      "140 Non-idempotent Schema Objects|11|14-14"}),
            summary(sql, o.sections));
  EXPECT_TRUE(o.notes.empty());
  EXPECT_EQ(sql.find("-- ####"), o.sections[0].begin);
  EXPECT_EQ(sql.find("SET NAMES"), o.sections[0].body_begin);
}

// A description line `-- # note` does not close the banner; the first
// line of only `#`s does.
TEST(Sections, hash_in_description) {
  EXPECT_EQ((std::vector<std::string>{"140 T|1|5-5"}),
            sections_of("-- ###\n-- MSM Section 140: T\n-- # note\n-- ###\nSELECT 1;\n"));
  // A closing line with trailing blanks.
  EXPECT_EQ((std::vector<std::string>{"140 T|1|4-3"}), sections_of("-- ###\n-- MSM Section 140: T\n-- ###  \n"));
}

// Titles: trimmed, may be empty, with or without the blank after `:`.
TEST(Sections, titles) {
  EXPECT_EQ((std::vector<std::string>{"140 T|1|4-3"}), sections_of("-- ###\n-- MSM Section 140: T   \n-- ###\n"));
  EXPECT_EQ((std::vector<std::string>{"140 |1|4-3"}), sections_of("-- ###\n-- MSM Section 140:\n-- ###\n"));
  EXPECT_EQ((std::vector<std::string>{"140 |1|4-3"}), sections_of("-- ###\n-- MSM Section 140: \n-- ###\n"));
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 140:T\n-- ###\n").empty());
}

// Not banners: an id of other than three digits, a line not at column 0, a
// description line without a blank after `--`, a blank line, no closing
// line, a breakout header, the banner in a block comment.
TEST(Sections, not_banners) {
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 14: T\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 1400: T\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n   -- MSM Section 150: T\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("  -- ###\n-- MSM Section 150: T\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 150: T\n  -- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 150: T\n--x\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 150: T\n\n-- ###\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 150: T\nSELECT 1;\n").empty());
  EXPECT_TRUE(sections_of("-- ###\n-- MSM Section 150: T\n").empty());
  EXPECT_TRUE(sections_of("-- ---\n-- MSM Section 150: T\nCREATE TABLE t (a INT);\n").empty());
  EXPECT_TRUE(sections_of("/*\n-- ###\n-- MSM Section 150: T\n-- ###\n*/\n").empty());
  EXPECT_TRUE(sections_of("--###\n-- MSM Section 150: T\n-- ###\n").empty());
}

// A banner-shaped text in a string literal is not a section (msm's regular
// expression finds it); nor is one in a routine body.
TEST(Sections, not_in_statements) {
  EXPECT_TRUE(sections_of("INSERT INTO t VALUES ('\n-- ###\n-- MSM Section 150: T\n-- ###\n');\n").empty());
  EXPECT_TRUE(sections_of("DELIMITER $$\n"
                          "CREATE PROCEDURE p()\n"
                          "BEGIN\n"
                          "-- ###\n"
                          "-- MSM Section 150: T\n"
                          "-- ###\n"
                          "  SELECT 1;\n"
                          "END$$\n"
                          "DELIMITER ;\n")
                  .empty());
  // Between statements of a DELIMITER block it is one.
  EXPECT_EQ((std::vector<std::string>{"150 T|3|6-6"}),
            sections_of("DELIMITER $$\n"
                        "CREATE PROCEDURE p() SELECT 1$$\n"
                        "-- ###\n"
                        "-- MSM Section 150: T\n"
                        "-- ###\n"
                        "CREATE PROCEDURE q() SELECT 1$$\n"));
}

// The splitter keeps a block comment and the comment lines after it in one
// comment-only statement: the banner is found in it.
TEST(Sections, after_block_comment) {
  EXPECT_EQ((std::vector<std::string>{"000 Script|5|9-9"}),
            sections_of("/*\n * License\n */\n\n-- ###\n-- MSM Section 000: Script\n-- desc\n-- ###\n\n"));
  EXPECT_EQ((std::vector<std::string>{"000 Script|2|6-5"}),
            sections_of("/* License */\n-- ###\n-- MSM Section 000: Script\n-- desc\n-- ###\n"));
  // A line in the block comment is not one of the banner's.
  EXPECT_TRUE(sections_of("/* a\n-- ###\n*/-- MSM Section 000: Script\n-- ###\n").empty());
}

// CRLF: the title has no \r, the body starts after the \r\n.
TEST(Sections, crlf) {
  const std::string sql = "-- ###\r\n-- MSM Section 140: T\r\n-- desc\r\n-- ###\r\nSELECT 1;\r\n";
  const auto o = outline_of(sql);
  ASSERT_EQ(1u, o.sections.size());
  EXPECT_EQ("T", o.sections[0].title);
  EXPECT_EQ(sql.find("SELECT"), o.sections[0].body_begin);
}

// A lone "\r" ends a line: a banner whose lines end with one is a banner,
// and one whose marker line is followed by an empty line ("\r\r\n") is none.
TEST(Sections, lone_cr) {
  EXPECT_EQ((std::vector<std::string>{"140 T|1|4-4"}), sections_of("-- ###\r-- MSM Section 140: T\r-- ###\rSELECT 1;\r"));
  EXPECT_TRUE(sections_of("-- ###\r\n-- MSM Section 140: T\r\r\n-- ###\r\n").empty());
  // In a block comment, a line after a lone "\r" is still in it.
  EXPECT_TRUE(sections_of("/* a\r-- ###\r-- MSM Section 140: T\r-- ###\r*/\r").empty());
  // Nor in a string, which the splitter, ending a `--` comment at "\n" only,
  // keeps in a comment statement.
  EXPECT_TRUE(sections_of("-- a\rSELECT '\r-- ###\r-- MSM Section 140: T\r-- ###\r';\r").empty());
  // An include ending in a lone "\r", followed by an empty script line.
  const auto o = build_outline(expand_sources("SOURCE 'inc.sql';\n\nSELECT 1;\n", "/p",
                                              test::files({{"/p/inc.sql", "-- ###\r-- MSM Section 140: T\r-- ###\r"}})),
                               pool(), Index_options{});
  ASSERT_EQ(1u, o.sections.size());
  EXPECT_EQ(1u, o.sections[0].source);
}

// The last banner ends the file, with no line break after it.
TEST(Sections, at_end_of_file) {
  const std::string sql = "-- ###\n-- MSM Section 140: T\n-- ###";
  const auto o = outline_of(sql);
  ASSERT_EQ(1u, o.sections.size());
  EXPECT_EQ(sql.size(), o.sections[0].body_begin);
  EXPECT_EQ(sql.size(), section_end(o.sections, 0, sql.size()));
}

// A repeated id gets a note on the later banner; both are listed.  Order
// is not checked.
TEST(Sections, duplicate_id) {
  const std::string sql = banner("150: A") + "CREATE TABLE t (a INT);\n" + banner("140: B") + banner("150: C");
  const auto o = outline_of(sql);
  EXPECT_EQ((std::vector<std::string>{"150 A|1|6-6", "140 B|7|12-11", "150 C|12|17-16"}), summary(sql, o.sections));
  ASSERT_EQ(1u, o.notes.size());
  EXPECT_EQ(Note_kind::duplicate_section, o.notes[0].kind);
  EXPECT_FALSE(o.notes[0].applied);
  EXPECT_EQ(o.sections[2].begin, o.notes[0].at);
  EXPECT_EQ("MSM Section 150 appears more than once; a file's section ids are unique", o.notes[0].message);
}

// The note sorts among the statements' notes.
TEST(Sections, duplicate_note_in_order) {
  const std::string sql = "ALTER TABLE x ADD c INT;\n" + banner("150: A") + banner("150: B") + "ALTER TABLE y ADD c INT;\n";
  const auto o = outline_of(sql);
  ASSERT_EQ(3u, o.notes.size());
  EXPECT_EQ(Note_kind::unknown_table, o.notes[0].kind);
  EXPECT_EQ(Note_kind::duplicate_section, o.notes[1].kind);
  EXPECT_EQ(Note_kind::unknown_table, o.notes[2].kind);
}

// The marker rule decides where a statement's leading comments stop: a
// line that is not a marker (two digits, indented) is a comment like any.
TEST(Sections, marker_rule_bounds_leading_comments) {
  auto has_leading_comments = [](const std::string &above) {
    const auto o = outline_of(above + "CREATE REST SERVICE /svc;\n");
    return o.catalog.rest_statements(o.catalog.rest_services().at(0)).at(0).leading_comments.has_value();
  };
  EXPECT_FALSE(has_leading_comments("-- MSM Section 180: REST\n"));
  EXPECT_FALSE(has_leading_comments("-- MSM Section 180:\n-- note\n"));
  EXPECT_TRUE(has_leading_comments("-- MSM Section 18: REST\n"));
  EXPECT_TRUE(has_leading_comments("  -- MSM Section 180: REST\n"));
  EXPECT_TRUE(has_leading_comments("-- MSM Section 180 REST\n"));
}

// Sections of included files: each file once, read whole, with `source`
// (a.sql split on its own, as its first directive selects one line; c.sql
// taken from the expanded text); a banner whose lines come partly from an
// include is none.
TEST(Sections, includes) {
  const auto read = test::files({
      {"/p/a.sql", "-- ###\n-- MSM Section 150: In A\n-- ###\nCREATE TABLE a (x INT);\n" + banner("150: Again")},
      {"/p/b.sql", "-- ###\n"},
      {"/p/c.sql", banner("170: In C")},
  });
  const std::string script = banner("140: Script") +            // 0-4
                             "SOURCE 'a.sql'[ln4:ln4];\n" +    // 5
                             "SOURCE 'a.sql';\n" +             // 6
                             "SOURCE 'b.sql';\n" +             // 7
                             "-- MSM Section 160: Half\n"      // 8
                             "-- ###\n" +                      // 9
                             banner("140: Twice") +            // 10-14
                             "SOURCE 'c.sql';\n";              // 15
  const auto o = build_outline(expand_sources(script, "/p", read), pool(), Index_options{});
  ASSERT_EQ(4u, o.includes.size());
  ASSERT_EQ(5u, o.sections.size());
  EXPECT_EQ((std::vector<std::string>{"140 Script|1|6-10", "140 Twice|11|16-16"}),
            summary(script, {o.sections[0], o.sections[1]}));
  EXPECT_EQ((std::vector<std::string>{"150 In A|1|4-4", "150 Again|5|10-9"}),
            summary(o.includes[0].text, {o.sections[2], o.sections[3]}));
  EXPECT_EQ((std::vector<std::string>{"170 In C|1|6-5"}), summary(o.includes[3].text, {o.sections[4]}));
  EXPECT_EQ((std::vector<uint32_t>{0, 0, 1, 1, 4}),
            (std::vector<uint32_t>{o.sections[0].source, o.sections[1].source, o.sections[2].source,
                                   o.sections[3].source, o.sections[4].source}));

  // The notes: the include's duplicate where its first directive stands,
  // the script's at its banner.
  ASSERT_EQ(2u, o.notes.size());
  EXPECT_EQ(Note_kind::duplicate_section, o.notes[0].kind);
  EXPECT_EQ(1u, o.notes[0].source);
  EXPECT_EQ("a.sql:5: MSM Section 150 appears more than once; a file's section ids are unique", o.notes[0].message);
  EXPECT_EQ(0u, o.notes[1].source);
  EXPECT_EQ(o.sections[1].begin, o.notes[1].at);

  const std::string json = outline_json(o, script, Line_map(script));
  EXPECT_NE(std::string::npos,
            json.find("\"sections\":[{\"id\":\"140\",\"title\":\"Script\",\"range\":{\"start\":{\"line\":0,"
                      "\"character\":0},\"end\":{\"line\":10,\"character\":0}},\"body_range\":{\"start\":{\"line\":5,"
                      "\"character\":0},\"end\":{\"line\":10,\"character\":0}}},"))
      << json;
  EXPECT_NE(std::string::npos,
            json.find("{\"id\":\"150\",\"title\":\"In A\",\"source\":0,\"range\":{\"start\":{\"line\":0,"
                      "\"character\":0},\"end\":{\"line\":4,\"character\":0}},\"body_range\":{\"start\":{\"line\":3,"
                      "\"character\":0},\"end\":{\"line\":4,\"character\":0}}}"))
      << json;
  EXPECT_NE(std::string::npos, json.find("{\"kind\":\"duplicate-section\",\"applied\":false,\"source\":0,"))
      << json;
}

// An include without a final line break: its banners are found, and so is
// a banner of the script right after its directive, which starts its own
// line again (expand_sources keeps the directive's line break).
TEST(Sections, include_without_final_line_break) {
  const auto read = test::files({{"/p/inc.sql", "CREATE TABLE i (c INT);\n-- ###\n-- MSM Section 020: In\n-- ###"}});
  const std::string script = "SOURCE 'inc.sql';\n" + banner("010: After");
  const auto o = build_outline(expand_sources(script, "/p", read), pool(), Index_options{});
  ASSERT_EQ(2u, o.sections.size());
  EXPECT_EQ((std::vector<std::string>{"010 After|2|7-6"}), summary(script, {o.sections[0]}));
  EXPECT_EQ(0u, o.sections[0].source);
  EXPECT_EQ("020", o.sections[1].id);
  EXPECT_EQ(1u, o.sections[1].source);
}

// The cases msm_plugin shares with the extension and this server
// (tests/fixtures/sections/, ORIGIN.md there): each script read alone, its
// sections as "<id> <title>|<banner line>|<body start>-<body end>", lines
// 1-based and inclusive.
TEST(Sections, shared_fixtures) {
  const std::filesystem::path dir = std::filesystem::path(MDBLS_SQL_FIXTURE_DIR) / ".." / "sections";
  std::vector<std::string> cases;
  for (const auto &e : std::filesystem::directory_iterator(dir)) {
    if (e.path().extension() == ".json") cases.push_back(e.path().stem().string());
  }
  std::sort(cases.begin(), cases.end());
  ASSERT_GE(cases.size(), 16u);
  for (const auto &name : cases) {
    SCOPED_TRACE(name);
    const std::string sql = test::read_fixture("../sections/" + name + ".sql");
    const std::string json = test::read_fixture("../sections/" + name + ".json");
    ASSERT_FALSE(sql.empty());
    rapidjson::Document d;
    ASSERT_FALSE(d.Parse(json.data(), json.size()).HasParseError());
    const auto &listed =
        d.HasMember("tokenizer") && d["tokenizer"].HasMember("sections") ? d["tokenizer"]["sections"] : d["sections"];
    std::vector<std::string> expected;
    for (const auto &s : listed.GetArray()) {
      expected.push_back(std::string(s["id"].GetString()) + " " + s["title"].GetString() + "|" +
                         std::to_string(s["banner_line"].GetInt()) + "|" +
                         std::to_string(s["body_start_line"].GetInt()) + "-" +
                         std::to_string(s["body_end_line"].GetInt()));
    }
    const auto o = outline_of(sql);
    EXPECT_EQ(expected, summary(sql, o.sections));
    const bool duplicate = d.HasMember("error") && std::string(d["error"].GetString()) == "duplicate-section";
    const bool noted = std::any_of(o.notes.begin(), o.notes.end(),
                                   [](const Note &n) { return n.kind == Note_kind::duplicate_section; });
    EXPECT_EQ(duplicate, noted);
  }
}

TEST(Sections, feature_is_listed) {
  EXPECT_NE(std::string::npos, outline_features_json().find("\"sections\""));
}

}  // namespace mdbls
