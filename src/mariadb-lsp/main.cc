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

// mariadb-lsp: the MariaDB language server and its command-line tools.
//
//   mariadb-lsp lsp              the language server, on stdin and stdout
//   mariadb-lsp check   FILE...  syntax errors, or success
//   mariadb-lsp outline FILE     the schema objects a file defines, as JSON
//   mariadb-lsp edit --edits R - schema edits applied to an MSM script, as JSON
//   mariadb-lsp describe FILE    what each statement does, as JSON
//   mariadb-lsp canonical -      canonical keys of queries and expressions, as JSON
//   mariadb-lsp split   FILE     the statement index of a SQL file
//   mariadb-lsp tokens  FILE     the tokens of every statement
//   mariadb-lsp tree    FILE     the parse tree of every statement
//   mariadb-lsp complete --at L:C FILE   completion candidates at a position
//   mariadb-lsp connections      the connections the shell's secret store holds

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cctype>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "mdbls/catalog_view.h"
#include "mdbls/charset.h"
#include "mdbls/completion.h"
#include "mdbls/connection_uri.h"
#include "mdbls/formatter.h"
#include "mdbls/live_catalog.h"
#include "mdbls/navigation.h"
#include "mdbls/secret_store.h"
#include "mdbls/line_map.h"
#include "mdbls/lsp/json_position.h"
#include "mdbls/lsp/server.h"
#include "mdbls/lsp/transport.h"
#include "mdbls/canonical.h"
#include "mdbls/describe.h"
#include "mdbls/outline.h"
#include "mdbls/migration_fold.h"
#include "mdbls/schema_edit.h"
#include "mdbls/parser_pool.h"
#include "mdbls/source_include.h"
#include "mdbls/sql_mode.h"
#include "mdbls/statement_index.h"
#include "mdbls/syntax_check.h"
#include "mdbls/syntax_tree.h"
#include "mdbparse.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <conio.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace {

constexpr int k_exit_ok = 0;
constexpr int k_exit_errors = 1;
constexpr int k_exit_usage = 2;

const char *const k_usage =
    "usage: mariadb-lsp <command> [options] FILE|-...\n"
    "       mariadb-lsp lsp [--stdio] [--mcp] [--threads N] [--log FILE] [--shell-bin-dir DIR]\n"
    "\n"
    "commands:\n"
    "  lsp      run the language server: LSP over stdin and stdout\n"
    "  check    check the syntax of SQL files: prints the errors, or nothing\n"
    "           (with --format json, a summary); exit 0 when there are none,\n"
    "           1 when there are\n"
    "  outline  the schema objects a SQL file defines, as JSON\n"
    "@OUTLINE_FEATURES@"
    "  edit     apply schema edits (--edits FILE) to a SQL file and the files its\n"
    "           SOURCE directives include: prints the text edits, the migration\n"
    "           DDL and the edited outline as JSON; writes no file; exit 1 when\n"
    "           the edits are refused\n"
    "@EDIT_OPS@"
    "           With --fold FILE in place of --edits and a SQL file: folds the\n"
    "           statements of a migration into fewer that do the same, as JSON\n"
    "           (docs/edit-format.md, Folding a migration)\n"
    "  format   print a SQL file with its statements laid out (queries, DML,\n"
    "           views, tables, routines, compound statements, GRANT, REVOKE,\n"
    "           users, REST SQL, when they parse; the rest, and the rows of a\n"
    "           dump, as they are)\n"
    "  describe what each statement of a SQL file does, as JSON: its verb,\n"
    "           kind, IF [NOT] EXISTS / OR REPLACE / TEMPORARY, the objects it\n"
    "           names, and the REST service and schema it acts on\n"
    "  canonical keys of view queries, of check, generated, default and\n"
    "           partitioning expressions and of PARTITION BY clauses (--request\n"
    "           FILE, or a FILE or - holding the request), as JSON: equal keys\n"
    "           mean the same, the server's own rewrites folded\n"
    "           (docs/canonical-format.md)\n"
    "@CANONICAL_KINDS@"
    "  split    list the statements of a SQL file\n"
    "  tokens   list the tokens of every statement of a SQL file\n"
    "  tree     print the parse tree of every statement of a SQL file\n"
    "  complete list the completion candidates at --at LINE:COL of a SQL file,\n"
    "           from the file's own schema objects (and --connection's)\n"
    "  connections\n"
    "           list the connections MariaDB Shell's secret store holds for the\n"
    "           MCP server and the GUI, by URI\n"
    "\n"
    "options:\n"
    "  --sql-mode LIST    the sql_mode at the start of the file; SET sql_mode in\n"
    "                     the file is followed from there\n"
    "  --delimiter D      the delimiter at the start of the file (default ;)\n"
    "  --charset NAME     the file's character set: utf8mb4 (default) or latin1;\n"
    "                     a file that is not valid UTF-8 is read as latin1 when it\n"
    "                     declares SET NAMES latin1 before its first non-UTF-8 byte\n"
    "  --version-id N     release id versioned comments are judged against\n"
    "                     (major*10000 + minor*100 + patch; default 130100)\n"
    "  --format tsv|json  output format (default tsv)\n"
    "  --text             split: include each statement's text in the output\n"
    "  --at LINE:COL      complete: the position, 1-based (COL in characters)\n"
    "  --edits FILE       edit: the schema edits, JSON (docs/edit-format.md)\n"
    "  --fold FILE        edit: the migration to fold, JSON (- for stdin)\n"
    "  --statements FILE  describe: the statements, a JSON array of strings, one\n"
    "                     statement per item, in place of FILE (- for stdin)\n"
    "  --request FILE     canonical: the request, JSON (- for stdin)\n"
    "  --ops              edit: print the ops this binary does, as JSON\n"
    "                     ({\"format\": 1, \"ops\": [...]}), and exit\n"
    "  --features         outline: print what this binary's outlines hold beyond\n"
    "                     format 1 as first published, as JSON ({\"format\": 1,\n"
    "                     \"features\": [...]}), and exit\n"
    "  --line-width N     format, edit: the width lines are kept within (default 80,\n"
    "                     0 = no limit)\n"
    "  --keyword-case upper|lower\n"
    "                     format: the case of keywords (default upper)\n"
    "  --indent tab|2|4   format, complete, edit: one level of indentation, a tab or 2\n"
    "                     or 4 spaces (format: default 2; complete: default a tab\n"
    "                     when the line has tabs, else 2)\n"
    "  --no-indent-clauses\n"
    "                     format, complete: a query's or DML statement's clauses\n"
    "                     at its first line's level, not one level deeper\n"
    "  --no-indent-routine-clauses\n"
    "                     format, complete: the same in routine bodies\n"
    "  --no-add-tables    complete: a column of a table not in the query adds\n"
    "                     no FROM or JOIN\n"
    "  --connection URI   check, outline, complete: read the sql_mode, the version\n"
    "                     and the catalog from this server (its password from the\n"
    "                     shell's secret store); check then also reports tables and\n"
    "                     columns the server does not have, as warnings.  The URI\n"
    "                     must not hold a password, and cannot use an SSH tunnel\n"
    "                     (only lsp --mcp reads those, through the client)\n"
    "  -p, --password     with --connection: ask for the password on the terminal\n"
    "                     instead of reading the secret store (takes no value)\n"
    "  --shell-bin-dir DIR\n"
    "                     where mariadb-shell and its secret store helpers are\n"
    "                     (default: mariadb-shell on PATH)\n"
    "  --threads N        check: parser threads (default: one per CPU core)\n"
    "  --max-errors N     check: stop listing errors after N per file (default 100)\n"
    "  --no-source        check, outline: take MSM SOURCE directives for SQL: do\n"
    "                     not read the files they include (check: report them as\n"
    "                     errors)\n"
    "  --source-dir DIR   check, outline, format, edit: the folder relative SOURCE paths\n"
    "                     are taken from (default: the FILE's; none for stdin)\n"
    "  --log FILE         lsp: write a log to FILE\n"
    "  --stdio            lsp: talk on stdin and stdout (the only transport)\n"
    "  --mcp              lsp: read connections' catalogs through the client, which\n"
    "                     has MariaDB Shell's MCP server (mariadb/dbCall requests),\n"
    "                     instead of connecting itself\n"
    "  --stats            print sizes and timings to stderr\n"
    "  --version          print \"mariadb-lsp <version>\" and exit\n"
    "  --help             this text\n"
    "\n"
    "Lines and columns are 1-based in text output and 0-based (LSP, UTF-16\n"
    "columns) in json output.\n"
    "\n"
    "exit: 0 done (check: no errors), 1 check found errors, 2 usage or\n"
    "      unreadable input\n";

struct Options {
  std::string command;
  std::vector<std::string> files;
  std::optional<mdbls::File_charset> charset;
  unsigned threads = 0;
  size_t max_errors = 100;
  mdbls::Index_options index;
  bool json = false;
  bool text = false;
  bool stats = false;
  std::string log;
  std::optional<mdbls::Position> at;  // 0-based
  std::string connection;
  bool ask_password = false;  // -p
  std::string shell_bin_dir;
  bool mcp = false;
  bool sql_mode_given = false;
  bool version_given = false;
  mdbls::Format_options format;
  std::string indent;  // --indent; "": not given
  bool source = true;  // expand MSM SOURCE directives (--no-source: not)
  bool add_tables = true;  // complete: --no-add-tables
  std::string source_dir;  // --source-dir, absolute; "": the file's folder
  std::string edits;       // edit: --edits FILE
  std::string fold;        // edit: --fold FILE
  std::string statements;  // describe: --statements FILE
  std::string request;     // canonical: --request FILE
  bool list_ops = false;   // edit: --ops
  bool list_features = false;  // outline: --features
};

// The usage text, with the `edit ops:` line (the ops this binary does), the
// `canonical kinds:` line (the item kinds it keys) and the
// `outline features:` line, which msm and the VS Code extension read to
// tell what they may send and expect.
std::string usage() {
  std::string u = k_usage;
  auto fill = [&u](const std::string &marker, const std::string &line) {
    const size_t at = u.find(marker);
    if (at != std::string::npos) u.replace(at, marker.size(), "           " + line + "\n");
  };
  fill("@EDIT_OPS@", "edit ops: " + mdbls::supported_edit_ops());
  fill("@CANONICAL_KINDS@", "canonical kinds: " + mdbls::supported_canonical_kinds());
  std::string features;
  for (const char *f : mdbls::outline_features()) features += std::string(" ") + f;
  fill("@OUTLINE_FEATURES@", "outline features:" + features);
  return u;
}

// The --connection server's catalog, read once.
std::shared_ptr<const mdbls::Live_snapshot> g_live;

using Clock = std::chrono::steady_clock;
using mdbls::lsp::write_position;

double ms_since(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

bool read_input(const std::string &path, std::string *out) {
  if (path == "-") {
    out->assign(std::istreambuf_iterator<char>(std::cin), {});
    return !std::cin.bad();
  }
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return false;
  const auto size = in.tellg();
  if (size < 0) return false;
  out->resize(static_cast<size_t>(size));
  in.seekg(0);
  return static_cast<bool>(in.read(out->data(), static_cast<std::streamsize>(out->size())));
}

const char *kind_name(mdbls::Statement_kind k) {
  return k == mdbls::Statement_kind::comment ? "comment" : "sql";
}

// "line:column", 1-based, as text output shows a position.
std::string lc(mdbls::Position p) {
  return std::to_string(p.line + 1) + ":" + std::to_string(p.character + 1);
}

// Writes `out` to stdout once it holds a megabyte, so output streams.
void flush_if_large(std::string &out) {
  if (out.size() > (1u << 20)) {
    std::cout << out;
    out.clear();
  }
}

// One line of tsv: control characters shown as \n, \t, \r.
std::string escape_tsv(std::string_view s, size_t max) {
  std::string out;
  for (const char c : s.substr(0, max)) {
    if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else {
      out.push_back(c);
    }
  }
  if (s.size() > max) out += "...";
  return out;
}

void run_split(const Options &o, const std::string &text, const mdbls::Line_map &lines,
               const mdbls::Statement_index &index) {
  const auto &stmts = index.statements();
  if (o.json) {
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartObject();
    w.Key("statements");
    w.StartArray();
    for (const auto &s : stmts) {
      w.StartObject();
      mdbls::lsp::write_statement_bounds(w, text, lines, s.begin, s.body_end, s.end);
      w.Key("kind");
      w.String(kind_name(s.kind));
      w.Key("delimiter");
      w.String(index.delimiters()[s.delimiter].c_str());
      w.Key("sql_mode");
      w.String(index.modes()[s.mode].mode.c_str());
      w.Key("sql_mode_known");
      w.Bool(index.modes()[s.mode].known);
      if (o.text) {
        const auto t = index.text_of(text, s);
        w.Key("text");
        w.String(t.data(), static_cast<rapidjson::SizeType>(t.size()));
      }
      w.EndObject();
    }
    w.EndArray();
    w.Key("open_at_end");
    if (const char *open = mdbls::open_context_name(index.open_at_end())) {
      w.String(open);
    } else {
      w.Null();
    }
    w.Key("errors");
    w.StartArray();
    for (const auto &e : index.errors()) w.String(e.c_str());
    w.EndArray();
    w.EndObject();
    std::cout << buf.GetString() << '\n';
    return;
  }

  std::string out;
  for (const auto &s : stmts) {
    const auto &mode = index.modes()[s.mode];
    out += lc(lines.position(text, s.begin)) + "-" + lc(lines.position(text, s.end)) + "\t" +
           kind_name(s.kind) + "\t" + escape_tsv(index.delimiters()[s.delimiter], 16) + "\t" +
           (mode.mode.empty() ? std::string("-") : mode.mode) + (mode.known ? "" : "?") + "\t" +
           escape_tsv(index.text_of(text, s), o.text ? std::string::npos : 60) + "\n";
    flush_if_large(out);
  }
  std::cout << out;
  if (const char *open = mdbls::open_context_name(index.open_at_end())) {
    std::cerr << "mariadb-lsp: the file ends inside an unterminated " << open << "\n";
  }
  for (const auto &e : index.errors()) std::cerr << "mariadb-lsp: " << e << "\n";
}

void run_tokens(const Options &o, const std::string &text, const mdbls::Line_map &lines,
                const mdbls::Statement_index &index) {
  mdbls::Parser_cache cache;
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  std::string out;
  if (o.json) w.StartArray();
  for (size_t i = 0; i < index.statements().size(); ++i) {
    const auto &s = index.statements()[i];
    if (s.kind != mdbls::Statement_kind::sql) continue;
    const auto stmt = index.text_of(text, s);
    // nullptr when the parser refuses the sql_mode.
    mdbp_parser *p = cache.get(index.modes()[s.mode].mode, o.index.version_id);
    mdbp_result r{};
    const mdbp_status st =
        p ? mdbp_lex_sql(p, stmt.data(), stmt.size(), &r) : MDBP_UNSUPPORTED;
    if (o.json) {
      w.StartObject();
      w.Key("statement");
      w.Uint64(i);
      w.Key("status");
      w.String(st == MDBP_OK ? "ok" : st == MDBP_UNSUPPORTED ? "unsupported" : "internal");
      w.Key("tokens");
      w.StartArray();
    } else if (st != MDBP_OK) {
      out += lc(lines.position(text, s.begin)) + "\t(not lexed: " +
             (p ? std::string("the statement is not valid UTF-8")
                : "sql_mode " + index.modes()[s.mode].mode + " is not supported") +
             ")\n";
      continue;
    }
    uint32_t last_offset = s.begin;
    mdbls::Position last = lines.position(text, s.begin);
    for (size_t k = 0; st == MDBP_OK && k < r.ntokens; ++k) {
      const auto &t = r.tokens[k];
      const auto begin = static_cast<uint32_t>(s.begin + t.byte_start);
      last = lines.position_after(text, last_offset, last, begin);
      last_offset = begin;
      if (o.json) {
        w.StartObject();
        w.Key("name");
        w.String(t.name);
        w.Key("begin");
        w.Uint(begin);
        w.Key("end");
        w.Uint(static_cast<uint32_t>(s.begin + t.byte_end));
        w.Key("start");
        write_position(w, last);
        w.EndObject();
        continue;
      }
      std::string_view tt;
      if (t.text != nullptr && t.byte_end > t.byte_start) {
        tt = std::string_view(t.text, static_cast<size_t>(t.byte_end - t.byte_start));
      }
      out += lc(last) + "\t" + t.name + "\t" + escape_tsv(tt, 80) + "\n";
    }
    if (o.json) {
      w.EndArray();
      w.EndObject();
    }
    flush_if_large(out);
  }
  if (o.json) {
    w.EndArray();
    std::cout << buf.GetString() << '\n';
  } else {
    std::cout << out;
  }
}

struct Check_summary {
  size_t sql_statements = 0;
  size_t errors = 0;
};

// `p` made absolute; as given when that fails.
std::filesystem::path absolute_or_given(const std::filesystem::path &p) {
  std::error_code ec;
  auto abs = std::filesystem::absolute(p, ec);
  return ec ? p : abs;
}

// The folder relative SOURCE paths of `file` are relative to: --source-dir,
// else the file's own; "" for stdin without --source-dir.
std::string source_dir(const Options &o, const std::string &file) {
  if (!o.source_dir.empty()) return o.source_dir;
  if (file == "-") return {};
  return absolute_or_given(file).parent_path().generic_string();
}

// Checks one file; writes text lines to `out` or one object to `w`.
Check_summary run_check(const Options &o, const std::string &file, const std::string &text,
                        const mdbls::Line_map &lines, const mdbls::Statement_index &index,
                        mdbls::Parser_pool &pool, std::string *out,
                        rapidjson::Writer<rapidjson::StringBuffer> *w) {
  mdbls::Check_options copts;
  copts.version_id = o.index.version_id;
  copts.source_directives = o.source;
  const auto results = mdbls::check_statements(text, index, pool, copts);

  Check_summary sum;
  struct Note {
    uint32_t offset;
    std::string message;
  };
  std::vector<Note> notes;
  mdbls::Unchecked_notes unchecked(index);
  for (size_t i = 0; i < results.size(); ++i) {
    const auto &st = index.statements()[i];
    if (st.kind == mdbls::Statement_kind::sql) ++sum.sql_statements;
    if (results[i].status == mdbls::Check_status::syntax_error) ++sum.errors;
    if (auto note = unchecked(i, results[i].status); !note.empty()) {
      notes.push_back({st.begin, std::move(note)});
    }
  }
  if (index.open_at_end() != mdbls::Open_context::none) ++sum.errors;
  for (const auto &e : index.errors()) notes.push_back({0, e});

  // MSM SOURCE directives: the files they include must be there, the
  // slices right.  Their statements are not parsed (Check_status).
  std::vector<mdbls::Source_problem> source_errors;
  std::vector<mdbls::Name_issue> issues;  // warnings
  if (o.source) {
    for (auto &p : mdbls::source_problems(mdbls::expand_sources(text, source_dir(o, file)))) {
      if (p.error) {
        ++sum.errors;
        source_errors.push_back(std::move(p));
      } else {
        issues.push_back({0, p.range, std::move(p.message)});
      }
    }
  }

  // With --connection: the tables and columns the server does not have.
  if (g_live) {
    mdbls::Outline_options oo;
    oo.version_id = o.index.version_id;
    auto outline = std::make_shared<mdbls::Outline>(mdbls::build_outline(text, index, pool, oo));
    mdbls::Catalog_view view;
    view.add({std::shared_ptr<const mdbls::Catalog>(outline, &outline->catalog),
              mdbls::Layer_kind::document, {}});
    view.add({g_live->catalog, mdbls::Layer_kind::live, g_live->server.current_schema});
    mdbls::Reference_options ro;
    ro.version_id = o.index.version_id;
    ro.initial_schema = g_live->server.current_schema;
    auto unknown = mdbls::unknown_names(text, index, view, pool, ro);
    issues.insert(issues.end(), unknown.begin(), unknown.end());
  }

  auto pos = [&](uint32_t off) { return lines.position(text, off); };
  if (w != nullptr) {
    w->StartObject();
    w->Key("file");
    w->String(file.c_str());
    w->Key("statements");
    w->Uint64(sum.sql_statements);
    w->Key("errors");
    w->StartArray();
    size_t listed = 0;
    for (size_t i = 0; i < results.size() && listed < o.max_errors; ++i) {
      const auto &c = results[i];
      if (c.status != mdbls::Check_status::syntax_error) continue;
      ++listed;
      w->StartObject();
      w->Key("start");
      write_position(*w, pos(c.error_offset));
      w->Key("offset");
      w->Uint(c.error_offset);
      w->Key("length");
      w->Uint(c.error_length);
      w->Key("token");
      w->String(c.error_token.c_str());
      w->Key("message");
      w->String(mdbls::syntax_error_near(text, c).c_str());
      w->Key("expected");
      w->StartArray();
      for (const auto &e : mdbls::readable_expected(c.expected)) w->String(e.c_str());
      w->EndArray();
      w->EndObject();
    }
    if (const char *open = mdbls::open_context_name(index.open_at_end())) {
      w->StartObject();
      w->Key("start");
      write_position(*w, pos(static_cast<uint32_t>(text.size())));
      w->Key("offset");
      w->Uint(static_cast<uint32_t>(text.size()));
      w->Key("length");
      w->Uint(0);
      w->Key("token");
      w->String("$end");
      w->Key("message");
      w->String((std::string("the file ends inside an unterminated ") + open).c_str());
      w->Key("expected");
      w->StartArray();
      w->EndArray();
      w->EndObject();
    }
    for (const auto &p : source_errors) {
      w->StartObject();
      w->Key("start");
      write_position(*w, pos(p.range.begin));
      w->Key("offset");
      w->Uint(p.range.begin);
      w->Key("length");
      w->Uint(p.range.end - p.range.begin);
      w->Key("token");
      w->String("SOURCE");
      w->Key("message");
      w->String(p.message.c_str());
      w->Key("expected");
      w->StartArray();
      w->EndArray();
      w->EndObject();
    }
    w->EndArray();
    if (g_live || !issues.empty()) {
      w->Key("warnings");
      w->StartArray();
      for (const auto &is : issues) {
        w->StartObject();
        w->Key("start");
        write_position(*w, pos(is.range.begin));
        w->Key("offset");
        w->Uint(is.range.begin);
        w->Key("length");
        w->Uint(is.range.end - is.range.begin);
        w->Key("message");
        w->String(is.message.c_str());
        w->EndObject();
      }
      w->EndArray();
    }
    w->Key("notes");
    w->StartArray();
    for (const auto &n : notes) {
      w->StartObject();
      w->Key("start");
      write_position(*w, pos(n.offset));
      w->Key("message");
      w->String(n.message.c_str());
      w->EndObject();
    }
    w->EndArray();
    w->EndObject();
    return sum;
  }

  auto where = [&](uint32_t off) { return file + ":" + lc(pos(off)); };
  size_t listed = 0;
  for (size_t i = 0; i < results.size(); ++i) {
    const auto &c = results[i];
    if (c.status != mdbls::Check_status::syntax_error) continue;
    if (listed++ == o.max_errors) {
      *out += file + ": more errors not listed\n";
      break;
    }
    *out += where(c.error_offset) + ": error: " + mdbls::syntax_error_message(text, c);
    *out += "\n";
  }
  if (const char *open = mdbls::open_context_name(index.open_at_end())) {
    *out += where(static_cast<uint32_t>(text.size())) +
            ": error: the file ends inside an unterminated " + open + "\n";
  }
  for (const auto &p : source_errors) *out += where(p.range.begin) + ": error: " + p.message + "\n";
  for (const auto &is : issues) *out += where(is.range.begin) + ": warning: " + is.message + "\n";
  for (const auto &n : notes) *out += where(n.offset) + ": note: " + n.message + "\n";
  return sum;
}

// A file read from disk, as UTF-8.  Returns false, after printing why, when
// the file is not valid UTF-8 and nothing says it is latin1.
bool to_utf8(const Options &o, const std::string &file, std::string *text,
             std::string *charset, std::vector<std::string> *notes) {
  // Line and column of `off`; the text before it must be valid UTF-8 (it is
  // the first invalid byte, or a position in converted text).
  auto where = [&](const std::string &t, size_t off) {
    const mdbls::Line_map lines(t);
    const uint32_t line = lines.line_of(static_cast<uint32_t>(off));
    const uint32_t start = lines.line_start(line);
    const uint32_t col = mdbls::utf16_length(std::string_view(t).substr(start, off - start));
    return file + ":" + lc({line, col});
  };
  bool latin1 = o.charset == mdbls::File_charset::latin1;
  const auto bad = latin1 ? std::nullopt : mdbls::first_invalid_utf8(*text);
  if (bad && !o.charset) {
    const auto declared = mdbls::declared_charset(*text, *bad);
    if (declared && mdbls::parse_charset_name(*declared) == mdbls::File_charset::latin1) {
      latin1 = true;
      notes->push_back("read as latin1, as its SET NAMES " + *declared + " declares");
    }
  }
  if (bad && !latin1) {
    char byte[8];
    std::snprintf(byte, sizeof byte, "0x%02X", static_cast<unsigned char>((*text)[*bad]));
    std::cerr << where(*text, *bad) << ": error: the file is not valid UTF-8 (byte " << byte
              << "); if it is Latin-1, use --charset latin1\n";
    return false;
  }
  if (!latin1) {
    *charset = "utf8mb4";
    return true;
  }
  *text = mdbls::latin1_to_utf8(*text);
  *charset = "latin1";
  // The whole file is read as latin1; say where it declares something else.
  for (const auto &d : mdbls::charset_declarations(*text)) {
    if (mdbls::parse_charset_name(d.name) != mdbls::File_charset::latin1) {
      notes->push_back(where(*text, d.offset) + ": note: the file declares SET NAMES " + d.name +
                       " here; it is read as latin1 throughout");
    }
  }
  return true;
}

// The parse tree of every statement, indented, tokens with their text.
void run_tree(const Options &o, const std::string &text, const mdbls::Line_map &lines,
              const mdbls::Statement_index &index) {
  mdbls::Parser_cache cache;
  std::string out;
  for (const auto &s : index.statements()) {
    if (s.kind != mdbls::Statement_kind::sql) continue;
    out += "-- statement at " + lc(lines.position(text, s.begin)) + "\n";
    mdbp_parser *p = cache.get(index.modes()[s.mode].mode, o.index.version_id, true);
    if (p == nullptr) {
      out += "(not parsed: sql_mode " + index.modes()[s.mode].mode + " is not supported)\n";
      continue;
    }
    const auto sql = index.text_of(text, s);
    mdbp_result r;
    mdbp_parse_sql(p, sql.data(), sql.size(), &r);
    const auto tree = mdbls::Syntax_tree::build(p, r, s.begin);
    if (!r.accepted) out += "(rejected; the trees built before the error follow)\n";
    std::vector<std::pair<uint32_t, int>> todo;
    for (auto it = tree.roots().rbegin(); it != tree.roots().rend(); ++it) todo.push_back({*it, 0});
    while (!todo.empty()) {
      const auto [n, depth] = todo.back();
      todo.pop_back();
      out.append(static_cast<size_t>(depth) * 2, ' ');
      out += tree.name(n);
      if (tree.is_token(n)) out += "  " + escape_tsv(tree.text(text, n), 60);
      out += "\n";
      const auto ch = tree.children(n);
      for (auto it = ch.rbegin(); it != ch.rend(); ++it) todo.push_back({*it, depth + 1});
    }
    flush_if_large(out);
  }
  std::cout << out;
}

void run_complete(const Options &o, const std::string &text, const mdbls::Line_map &lines,
                  const mdbls::Statement_index &index, mdbls::Parser_pool &pool) {
  mdbls::Outline_options oo;
  oo.version_id = o.index.version_id;
  auto outline = std::make_shared<mdbls::Outline>(mdbls::build_outline(text, index, pool, oo));
  const uint32_t offset = lines.offset(text, *o.at);
  mdbls::Catalog_view view;
  view.add({std::shared_ptr<const mdbls::Catalog>(outline, &outline->catalog),
            mdbls::Layer_kind::document, {}});
  if (g_live) view.add({g_live->catalog, mdbls::Layer_kind::live, g_live->server.current_schema});
  const auto at = mdbls::statement_at(index, offset);
  view.set_current_schema(mdbls::schema_in_use(text, index, at ? *at : index.find(offset)));
  mdbls::Parser_cache cache;
  mdbls::Completion_options co;
  co.version_id = o.index.version_id;
  co.indent = o.indent;
  co.indent_clauses = o.format.indent_clauses;
  co.indent_routine_clauses = o.format.indent_routine_clauses;
  co.add_tables = o.add_tables;
  auto t0 = Clock::now();
  const auto list = mdbls::complete(text, index, offset, view, cache, co);
  const double first_ms = ms_since(t0);
  // With --stats, the time of a warm call too: the first one also builds
  // the keyword tables and the parsers.
  std::vector<double> warm;
  for (int k = 0; o.stats && k < 20; ++k) {
    t0 = Clock::now();
    (void)mdbls::complete(text, index, offset, view, cache, co);
    warm.push_back(ms_since(t0));
  }
  std::sort(warm.begin(), warm.end());
  if (o.json) {
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartObject();
    w.Key("context");
    w.String(mdbls::name_kind_name(list.context));
    w.Key("prefix");
    w.String(list.prefix.c_str());
    w.Key("replace");
    mdbls::lsp::write_range(w, text, lines, list.replace_begin, list.replace_end);
    w.Key("incomplete");
    w.Bool(list.incomplete);
    w.Key("items");
    w.StartArray();
    for (const auto &it : list.items) {
      w.StartObject();
      w.Key("label");
      w.String(it.label.c_str());
      w.Key("kind");
      w.String(mdbls::completion_kind_name(it.kind));
      w.Key("detail");
      w.String(it.detail.c_str());
      w.Key("insert");
      w.String(it.insert_text.c_str());
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    std::cout << buf.GetString() << '\n';
  } else {
    std::cout << "# context " << mdbls::name_kind_name(list.context) << ", prefix '"
              << list.prefix << "', " << list.items.size() << " items"
              << (list.incomplete ? " (more)" : "") << "\n";
    for (const auto &it : list.items) {
      std::cout << mdbls::completion_kind_name(it.kind) << '\t' << it.label << '\t'
                << escape_tsv(it.detail, 80) << '\n';
    }
  }
  if (o.stats) {
    std::fprintf(stderr, "complete: first %.2f ms, warm median %.2f ms, max %.2f ms\n", first_ms,
                 warm[warm.size() / 2], warm.back());
  }
}

std::optional<Options> parse_args(int argc, char **argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value = [&]() -> std::optional<std::string> {
      if (i + 1 >= argc) {
        std::cerr << "mariadb-lsp: " << arg << " needs a value\n";
        return std::nullopt;
      }
      return std::string(argv[++i]);
    };
    // The value as a decimal number; nullopt, after saying why, when it is not.
    auto number = [&]() -> std::optional<unsigned long> {
      const auto v = value();
      if (!v) return std::nullopt;
      char *end = nullptr;
      const unsigned long n = std::strtoul(v->c_str(), &end, 10);
      if (v->empty() || *end != '\0') {
        std::cerr << "mariadb-lsp: " << arg << " needs a number\n";
        return std::nullopt;
      }
      return n;
    };
    if (arg == "--help" || arg == "-h") {
      std::cout << usage();
      std::exit(k_exit_ok);
    } else if (arg == "--version") {
      std::cout << "mariadb-lsp " MDBLS_VERSION "\n";
      std::exit(k_exit_ok);
    } else if (arg == "--ops") {
      o.list_ops = true;
    } else if (arg == "--features") {
      o.list_features = true;
    } else if (arg == "--sql-mode") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.index.sql_mode = *v;
      o.sql_mode_given = true;
    } else if (arg == "--charset") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.charset = mdbls::parse_charset_name(*v);
      if (!o.charset) {
        std::cerr << "mariadb-lsp: --charset is utf8mb4 or latin1\n";
        return std::nullopt;
      }
    } else if (arg == "--delimiter") {
      const auto v = value();
      if (!v || v->empty()) return std::nullopt;
      o.index.delimiter = *v;
    } else if (arg == "--version-id") {
      const auto n = number();
      if (!n) return std::nullopt;
      if (!mdbls::version_id_supported(*n)) {
        std::cerr << "mariadb-lsp: --version-id " << *n
                  << " is not a release id the parser accepts (major*10000 + minor*100 + patch)\n";
        return std::nullopt;
      }
      o.index.version_id = *n;
      o.version_given = true;
    } else if (arg == "--connection") {
      const auto v = value();
      if (!v) return std::nullopt;
      const auto uri = mdbls::parse_connection_uri(*v);
      if (!uri) {
        std::cerr << "mariadb-lsp: --connection is not a connection URI\n";
        return std::nullopt;
      }
      // A password on the command line is seen by ps and kept in shell
      // histories.
      if (uri->password) {
        std::cerr << "mariadb-lsp: --connection must not hold a password: use -p, or store it "
                     "with MariaDB Shell\n";
        return std::nullopt;
      }
      // Before -p asks for a password.
      if (mdbls::is_ssh_scheme(uri->scheme)) {
        std::cerr << "mariadb-lsp: --connection: " << mdbls::ssh_tunnel_refusal(uri->scheme)
                  << "\n";
        return std::nullopt;
      }
      o.connection = *v;
    } else if (arg == "-p" || arg == "--password") {
      o.ask_password = true;
    } else if (arg.starts_with("-p") || arg.starts_with("--password=")) {
      std::cerr << "mariadb-lsp: -p takes no value: the password is asked for on the terminal\n";
      return std::nullopt;
    } else if (arg == "--shell-bin-dir") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.shell_bin_dir = *v;
    } else if (arg == "--threads") {
      const auto n = number();
      if (!n) return std::nullopt;
      o.threads = static_cast<unsigned>(*n);
    } else if (arg == "--no-source") {
      o.source = false;
    } else if (arg == "--source-dir") {
      const auto v = value();
      if (!v) return std::nullopt;
      if (v->empty()) {
        std::cerr << "mariadb-lsp: --source-dir needs a folder\n";
        return std::nullopt;
      }
      o.source_dir = *v;
    } else if (arg == "--edits") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.edits = *v;
    } else if (arg == "--fold") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.fold = *v;
    } else if (arg == "--statements") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.statements = *v;
    } else if (arg == "--request") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.request = *v;
    } else if (arg == "--max-errors") {
      const auto n = number();
      if (!n) return std::nullopt;
      o.max_errors = *n;
    } else if (arg == "--format") {
      auto v = value();
      if (!v || (*v != "tsv" && *v != "json")) {
        std::cerr << "mariadb-lsp: --format is tsv or json\n";
        return std::nullopt;
      }
      o.json = *v == "json";
    } else if (arg == "--log") {
      const auto v = value();
      if (!v) return std::nullopt;
      o.log = *v;
    } else if (arg == "--at") {
      const auto v = value();
      if (!v) return std::nullopt;
      unsigned line = 0, col = 0;
      if (std::sscanf(v->c_str(), "%u:%u", &line, &col) != 2 || line == 0 || col == 0) {
        std::cerr << "mariadb-lsp: --at is LINE:COL, both from 1\n";
        return std::nullopt;
      }
      o.at = mdbls::Position{line - 1, col - 1};
    } else if (arg == "--line-width") {
      const auto n = number();
      if (!n) return std::nullopt;
      o.format.line_width = *n;
    } else if (arg == "--keyword-case") {
      const auto v = value();
      if (!v || (*v != "upper" && *v != "lower")) {
        std::cerr << "mariadb-lsp: --keyword-case is upper or lower\n";
        return std::nullopt;
      }
      o.format.upper_case_keywords = *v == "upper";
    } else if (arg == "--indent") {
      const auto v = value();
      if (!v || (*v != "tab" && *v != "2" && *v != "4")) {
        std::cerr << "mariadb-lsp: --indent is tab, 2 or 4\n";
        return std::nullopt;
      }
      o.indent = *v == "tab" ? "\t" : std::string(*v == "2" ? 2 : 4, ' ');
    } else if (arg == "--no-add-tables") {
      o.add_tables = false;
    } else if (arg == "--no-indent-clauses") {
      o.format.indent_clauses = false;
    } else if (arg == "--no-indent-routine-clauses") {
      o.format.indent_routine_clauses = false;
    } else if (arg == "--stdio") {
      // The default and only transport.
    } else if (arg == "--mcp") {
      o.mcp = true;
    } else if (arg == "--text") {
      o.text = true;
    } else if (arg == "--stats") {
      o.stats = true;
    } else if (o.command.empty() && arg.rfind("-", 0) != 0) {
      o.command = arg;
    } else if (arg == "-" || arg.rfind("-", 0) != 0) {
      o.files.push_back(arg);
    } else {
      std::cerr << "mariadb-lsp: unexpected argument " << arg << "\n";
      return std::nullopt;
    }
  }
  if (o.command != "split" && o.command != "tokens" && o.command != "check" &&
      o.command != "tree" && o.command != "outline" && o.command != "lsp" &&
      o.command != "complete" && o.command != "connections" && o.command != "format" &&
      o.command != "edit" && o.command != "describe" && o.command != "canonical") {
    std::cerr << (o.command.empty() ? std::string("mariadb-lsp: no command given\n")
                                    : "mariadb-lsp: unknown command " + o.command + "\n")
              << usage();
    return std::nullopt;
  }
  if (o.list_ops) {
    // The ops alone: no file, no --edits.
    if (o.command != "edit" || !o.files.empty() || !o.edits.empty() || !o.fold.empty()) {
      std::cerr << "mariadb-lsp: --ops goes with edit alone\n";
      return std::nullopt;
    }
    return o;
  }
  if (o.list_features) {
    // The features alone: no file.
    if (o.command != "outline" || !o.files.empty()) {
      std::cerr << "mariadb-lsp: --features goes with outline alone\n";
      return std::nullopt;
    }
    return o;
  }
  if (!o.fold.empty()) {
    // The migration alone: no SQL file, no --edits, no --source-dir.
    if (o.command != "edit") {
      std::cerr << "mariadb-lsp: --fold goes with edit\n";
      return std::nullopt;
    }
    if (!o.edits.empty() || !o.files.empty() || !o.source_dir.empty() || !o.connection.empty()) {
      std::cerr << "mariadb-lsp: edit --fold takes no --edits, file, --source-dir or --connection\n";
      return std::nullopt;
    }
    return o;
  }
  if (!o.source_dir.empty()) {
    if (o.command != "check" && o.command != "outline" && o.command != "format" &&
        o.command != "edit") {
      std::cerr << "mariadb-lsp: --source-dir goes with check, outline, format and edit\n";
      return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(o.source_dir, ec)) {
      std::cerr << "mariadb-lsp: --source-dir " << o.source_dir << ": not a folder\n";
      return std::nullopt;
    }
    // Absolute, as a FILE's folder is; resolve_source_path folds the paths.
    o.source_dir = absolute_or_given(o.source_dir).generic_string();
  }
  if (o.ask_password && o.connection.empty()) {
    std::cerr << "mariadb-lsp: -p goes with --connection\n";
    return std::nullopt;
  }
  if (!o.request.empty() && o.command != "canonical") {
    std::cerr << "mariadb-lsp: --request goes with canonical\n";
    return std::nullopt;
  }
  if (o.command == "lsp" || o.command == "connections") {
    if (o.ask_password) {
      std::cerr << "mariadb-lsp: " << o.command << " takes no -p\n";
      return std::nullopt;
    }
    if (!o.files.empty()) {
      std::cerr << "mariadb-lsp: " << o.command << " takes no files\n";
      return std::nullopt;
    }
    return o;
  }
  if (o.command == "canonical") {
    if (!o.connection.empty() || !o.statements.empty() || !o.edits.empty()) {
      std::cerr << "mariadb-lsp: canonical takes no --connection, --statements or --edits\n";
      return std::nullopt;
    }
    if (o.request.empty() && o.files.size() == 1) o.request = o.files[0];
    if (o.request.empty()) {
      std::cerr << "mariadb-lsp: canonical needs --request FILE (or - for stdin)\n";
      return std::nullopt;
    }
    if (o.files.size() > 1 || (!o.files.empty() && o.files[0] != o.request)) {
      std::cerr << "mariadb-lsp: canonical takes --request or a file, not both\n";
      return std::nullopt;
    }
    return o;
  }
  if (!o.statements.empty()) {
    // The statements in place of a file.
    if (o.command != "describe") {
      std::cerr << "mariadb-lsp: --statements goes with describe\n";
      return std::nullopt;
    }
    if (!o.files.empty()) {
      std::cerr << "mariadb-lsp: describe takes --statements or a file, not both\n";
      return std::nullopt;
    }
    if (!o.edits.empty()) {
      std::cerr << "mariadb-lsp: --edits goes with edit\n";
      return std::nullopt;
    }
    return o;
  }
  if (o.files.empty()) {
    std::cerr << "mariadb-lsp: no input file (use - for stdin)\n";
    return std::nullopt;
  }
  if ((o.command == "edit") != !o.edits.empty()) {
    std::cerr << (o.edits.empty() ? "mariadb-lsp: edit needs --edits FILE\n"
                                  : "mariadb-lsp: --edits goes with edit\n");
    return std::nullopt;
  }
  if (o.command == "complete" && !o.at) {
    std::cerr << "mariadb-lsp: complete needs --at LINE:COL\n";
    return std::nullopt;
  }
  if (o.command != "check" && o.files.size() > 1) {
    std::cerr << "mariadb-lsp: " << o.command << " takes one file\n";
    return std::nullopt;
  }
  return o;
}

// describe --statements FILE: one description per item of a JSON array of
// strings; exit 2 when the file cannot be read or is not such an array.
int run_describe_list(const Options &o, mdbls::Parser_pool &pool) {
  std::string json;
  if (!read_input(o.statements, &json)) {
    std::cerr << "mariadb-lsp: cannot read " << o.statements << "\n";
    return k_exit_usage;
  }
  rapidjson::Document doc;
  doc.Parse(json.data(), json.size());
  std::vector<std::string> items;
  bool strings = !doc.HasParseError() && doc.IsArray();
  if (strings) {
    for (const auto &v : doc.GetArray()) {
      if (!v.IsString()) {
        strings = false;
        break;
      }
      items.emplace_back(v.GetString(), v.GetStringLength());
    }
  }
  if (!strings) {
    std::cerr << "mariadb-lsp: --statements " << o.statements << ": not a JSON array of strings\n";
    return k_exit_usage;
  }
  mdbls::Describe_options dop;
  dop.version_id = o.index.version_id;
  dop.sql_mode = o.index.sql_mode;
  std::cout << mdbls::describe_list_json(mdbls::describe_list(items, pool, dop)) << '\n';
  return 0;
}

// canonical: the keys of a request's items, as JSON; exit 2 when the
// request cannot be read or is not one.
int run_canonical(const Options &o) {
  std::string json;
  if (!read_input(o.request, &json)) {
    std::cerr << "mariadb-lsp: cannot read " << o.request << "\n";
    return k_exit_usage;
  }
  mdbls::Canonical_request request;
  std::string error;
  if (!mdbls::parse_canonical_request(json, &request, &error)) {
    std::cerr << "mariadb-lsp: --request " << o.request << ": " << error << "\n";
    return k_exit_usage;
  }
  mdbls::Canonical_options co;
  co.sql_mode = o.index.sql_mode;
  co.version_id = o.index.version_id;
  mdbls::Parser_cache cache;
  std::vector<mdbls::Canonical_result> results;
  results.reserve(request.items.size());
  for (const auto &item : request.items) {
    results.push_back(mdbls::canonical_key(request.catalog, item, cache, co));
  }
  std::cout << mdbls::canonical_json(results) << '\n';
  return k_exit_ok;
}

// edit --fold: the migration folded; the answer or the error as JSON.
int run_fold(const Options &o) {
  std::string json;
  if (!read_input(o.fold, &json)) {
    std::cerr << "mariadb-lsp: cannot read " << o.fold << "\n";
    return k_exit_usage;
  }
  auto parsed = mdbls::parse_fold_request(json);
  if (auto *err = std::get_if<mdbls::Edit_error>(&parsed)) {
    std::cout << mdbls::fold_error_json(*err) << '\n';
    return k_exit_errors;
  }
  mdbls::Fold_options fo;
  fo.sql_mode = o.index.sql_mode;
  fo.version_id = o.index.version_id;
  mdbls::Parser_cache cache;
  std::cout << mdbls::fold_result_json(mdbls::fold_migration(std::get<mdbls::Fold_request>(parsed), cache, fo))
            << '\n';
  return k_exit_ok;
}

// edit: the request applied to `text`; the result or the error as JSON.
int run_edit(const Options &o, const std::string &file, const std::string &text,
             mdbls::Parser_pool &pool) {
  std::string request;
  if (!read_input(o.edits, &request)) {
    std::cerr << "mariadb-lsp: cannot read " << o.edits << "\n";
    return k_exit_usage;
  }
  auto parsed = mdbls::parse_edit_request(request);
  if (auto *err = std::get_if<mdbls::Edit_error>(&parsed)) {
    std::cout << mdbls::edit_error_json(*err) << '\n';
    return k_exit_errors;
  }
  mdbls::Edit_options eo;
  eo.index = o.index;
  eo.format = o.format;
  eo.format.version_id = o.index.version_id;
  if (!o.indent.empty()) eo.format.indent = o.indent;
  eo.source_dir = source_dir(o, file);
  eo.script_file = file;
  auto result = mdbls::apply_schema_edits(text, std::get<mdbls::Edit_request>(parsed), pool, eo);
  if (auto *err = std::get_if<mdbls::Edit_error>(&result)) {
    std::cout << mdbls::edit_error_json(*err) << '\n';
    return k_exit_errors;
  }
  std::cout << mdbls::edit_result_json(std::get<mdbls::Edit_result>(result), file, eo.source_dir)
            << '\n';
  return k_exit_ok;
}

int run_lsp(const Options &o) {
  std::ofstream log;
  mdbls::lsp::Server_options so;
  so.threads = o.threads;
  so.defaults = o.index;
  so.defaults.sql_mode = mdbls::normalize_sql_mode(o.index.sql_mode);
  so.shell_bin_dir = o.shell_bin_dir;
  so.mcp = o.mcp;
  if (!o.log.empty()) {
    log.open(o.log, std::ios::app);
    if (!log) {
      std::cerr << "mariadb-lsp: cannot open " << o.log << "\n";
      return k_exit_usage;
    }
    so.log = &log;
  }
  mdbls::lsp::Fd_input in(0);
  mdbls::lsp::Fd_output out(1);
  mdbls::lsp::Server server(in, out, so);
  return server.run();
}

}  // namespace

// mariadb-lsp connections
int run_connections(const Options &o) {
  const mdbls::Secret_store store({o.shell_bin_dir, ""});
  if (!store.error().empty()) {
    std::cerr << "mariadb-lsp: " << store.error() << "\n";
    return k_exit_usage;
  }
  std::string error;
  const auto conns = store.connections(&error);
  if (!error.empty()) {
    std::cerr << "mariadb-lsp: " << error << "\n";
    return k_exit_usage;
  }
  if (o.json) {
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartArray();
    for (const auto &c : conns) {
      w.StartObject();
      w.Key("kind");
      w.String(c.kind.c_str());
      w.Key("uri");
      w.String(c.uri.c_str());
      w.Key("normalized");
      const auto n = mdbls::normalize_connection_uri(c.uri);
      if (n) {
        w.String(n->c_str());
      } else {
        w.Null();
      }
      w.EndObject();
    }
    w.EndArray();
    std::cout << buf.GetString() << '\n';
  } else {
    for (const auto &c : conns) std::cout << c.kind << '\t' << c.uri << '\n';
  }
  return k_exit_ok;
}

// A URI as it may be shown: normalized.
std::string redacted(const std::string &uri) {
  return mdbls::normalize_connection_uri(uri).value_or("(the URI)");
}

// A line read from the terminal without echoing it, after `prompt`;
// nullopt when there is no terminal or no line was entered.
std::optional<std::string> ask_hidden(const std::string &prompt) {
  std::string line;
#ifdef _WIN32
  _cputs(prompt.c_str());
  for (;;) {
    const wint_t c = _getwch();
    if (c == L'\r' || c == L'\n') break;
    if (c == 3 || c == WEOF) {  // Ctrl-C, or no console
      _cputs("\r\n");
      std::fill(line.begin(), line.end(), '\0');
      return std::nullopt;
    }
    if (c == 0 || c == 0xE0) {
      // A function or arrow key: its second code is not text.
      (void)_getwch();
      continue;
    }
    if (c == L'\b') {
      // Back one UTF-8 character.
      while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80) line.pop_back();
      if (!line.empty()) line.pop_back();
      continue;
    }
    char utf8[4];
    const int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t *>(&c), 1, utf8,
                                      sizeof utf8, nullptr, nullptr);
    line.append(utf8, n > 0 ? static_cast<size_t>(n) : 0);
  }
  _cputs("\r\n");
#else
  // The controlling terminal, else stdin when it is a terminal.
  int fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
  if (fd < 0 && ::isatty(0)) fd = ::dup(0);
  if (fd < 0) return std::nullopt;
  termios saved{};
  const bool tty = ::tcgetattr(fd, &saved) == 0;
  if (tty) {
    // No echo, and Ctrl-C read as a character: a signal would end the
    // process with the terminal left silent.
    termios quiet = saved;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO | ISIG);
    ::tcsetattr(fd, TCSAFLUSH, &quiet);
  }
  (void)!::write(fd, prompt.data(), prompt.size());
  char c;
  bool ended = false;        // by Return, not by the end of the input
  bool interrupted = false;  // Ctrl-C
  while (::read(fd, &c, 1) == 1) {
    if (c == '\n' || c == '\r') {
      ended = true;
      break;
    }
    if (static_cast<unsigned char>(c) == saved.c_cc[VINTR]) {
      interrupted = true;
      break;
    }
    line.push_back(c);
  }
  if (tty) ::tcsetattr(fd, TCSAFLUSH, &saved);
  (void)!::write(fd, "\n", 1);
  ::close(fd);
  if (interrupted) {
    std::fill(line.begin(), line.end(), '\0');
    std::raise(SIGINT);
    return std::nullopt;
  }
  if (!tty || !ended) {
    std::fill(line.begin(), line.end(), '\0');
    return std::nullopt;
  }
#endif
  return line;
}

// --connection: reads the server's catalog, sql_mode and version once.
bool read_connection(Options &o) {
  const auto uri = mdbls::parse_connection_uri(o.connection);
  std::string error;
  std::optional<std::string> password;
  if (o.ask_password) {
    password = ask_hidden("Password for " + redacted(o.connection) + ": ");
    if (!password) {
      std::cerr << "mariadb-lsp: -p needs a password typed on a terminal\n";
      return false;
    }
  } else {
    const mdbls::Secret_store store({o.shell_bin_dir, ""});
    password = store.password_for(o.connection, nullptr, &error);
    if (!password) {
      std::cerr << "mariadb-lsp: --connection " << redacted(o.connection) << ": " << error
                << " (use -p to type the password)\n";
      return false;
    }
  }
  auto snap = mdbls::fetch_live_catalog(*uri, std::move(*password), &error);
  if (!snap) {
    std::cerr << "mariadb-lsp: --connection " << redacted(o.connection) << ": " << error << "\n";
    return false;
  }
  if (!o.sql_mode_given) o.index.sql_mode = mdbls::normalize_sql_mode(snap->server.sql_mode);
  if (!o.version_given && mdbls::version_id_supported(snap->server.version_id)) {
    o.index.version_id = snap->server.version_id;
  }
  if (o.stats) {
    std::fprintf(stderr, "connection: server %s, sql_mode %s, %zu tables, %zu columns\n",
                 snap->server.version.c_str(), snap->server.sql_mode.c_str(), snap->tables,
                 snap->columns);
  }
  g_live = std::make_shared<const mdbls::Live_snapshot>(std::move(*snap));
  return true;
}

int main(int argc, char **argv) {
  auto o = parse_args(argc, argv);
  if (!o) return k_exit_usage;
  if (o->list_ops) {
    std::cout << mdbls::edit_ops_json() << "\n";
    return k_exit_ok;
  }
  if (o->list_features) {
    std::cout << mdbls::outline_features_json() << "\n";
    return k_exit_ok;
  }
  if (o->command == "lsp") return run_lsp(*o);
  if (o->command == "connections") return run_connections(*o);
  if (o->command == "canonical") return run_canonical(*o);
  if (!o->fold.empty()) return run_fold(*o);
  if (!o->connection.empty() && !read_connection(*o)) return k_exit_usage;

  std::unique_ptr<mdbls::Parser_pool> pool;
  if (o->command == "check" || o->command == "outline" || o->command == "complete" ||
      o->command == "edit" || o->command == "describe") {
    pool = std::make_unique<mdbls::Parser_pool>(o->threads);
  }
  if (!o->statements.empty()) return run_describe_list(*o, *pool);

  rapidjson::StringBuffer json_buf;
  rapidjson::Writer<rapidjson::StringBuffer> json(json_buf);
  if (o->command == "check" && o->json) {
    json.StartObject();
    json.Key("files");
    json.StartArray();
  }

  size_t total_errors = 0;
  bool unreadable = false;
  for (const auto &file : o->files) {
    auto t0 = Clock::now();
    std::string text;
    if (!read_input(file, &text)) {
      std::cerr << "mariadb-lsp: cannot read " << file << "\n";
      return k_exit_usage;
    }
    std::string charset;
    std::vector<std::string> charset_notes;
    if (!to_utf8(*o, file, &text, &charset, &charset_notes)) {
      unreadable = true;
      continue;
    }
    for (const auto &n : charset_notes) {
      std::cerr << (n.rfind(file + ":", 0) == 0 ? n : file + ": note: " + n) << "\n";
    }
    // edit indexes the script itself, with its includes expanded.
    if (o->command == "edit") return run_edit(*o, file, text, *pool);
    const double read_ms = ms_since(t0);

    t0 = Clock::now();
    const mdbls::Line_map lines(text);
    const double lines_ms = ms_since(t0);

    t0 = Clock::now();
    const auto index = mdbls::Statement_index::build_parallel(text, o->index, o->threads);
    const double index_ms = ms_since(t0);

    t0 = Clock::now();
    if (o->command == "split") {
      run_split(*o, text, lines, index);
    } else if (o->command == "describe") {
      mdbls::Describe_options dop;
      dop.version_id = o->index.version_id;
      const auto descriptions = mdbls::describe_statements(text, index, *pool, dop);
      std::cout << mdbls::describe_json(descriptions, text, index, lines) << '\n';
    } else if (o->command == "tokens") {
      run_tokens(*o, text, lines, index);
    } else if (o->command == "tree") {
      run_tree(*o, text, lines, index);
    } else if (o->command == "complete") {
      run_complete(*o, text, lines, index, *pool);
    } else if (o->command == "format") {
      mdbls::Parser_cache cache;
      mdbls::Format_options fo = o->format;
      fo.version_id = o->index.version_id;
      if (!o->indent.empty()) fo.indent = o->indent;
      const std::string out = mdbls::apply_edits(
          text, mdbls::format_sql(text, index, 0, static_cast<uint32_t>(text.size()), cache, fo));
      // In the file's own character set.
      std::cout << (charset == "latin1" ? mdbls::utf8_to_latin1(out) : out);
    } else if (o->command == "outline") {
      mdbls::Outline_options oo;
      oo.version_id = o->index.version_id;
      auto expansion = o->source ? mdbls::expand_sources(text, source_dir(*o, file))
                                 : mdbls::Source_expansion{};
      const auto outline = expansion.empty()
                               ? mdbls::build_outline(text, index, *pool, oo)
                               : mdbls::build_outline(std::move(expansion), *pool, o->index, oo);
      std::cout << mdbls::outline_json(outline, text, lines, file) << '\n';
    } else {
      std::string out;
      const auto sum = run_check(*o, file, text, lines, index, *pool, &out,
                                 o->json ? &json : nullptr);
      std::cout << out;
      total_errors += sum.errors;
    }
    std::cout.flush();
    const double output_ms = ms_since(t0);

    if (o->stats) {
      std::fprintf(stderr,
                   "%s: bytes %zu, lines %u, statements %zu, sql_modes %zu\n"
                   "read %.1f ms, line map %.1f ms, index %.1f ms, %s %.1f ms%s\n",
                   file.c_str(), text.size(), lines.line_count(), index.statements().size(),
                   index.modes().size(), read_ms, lines_ms, index_ms, o->command.c_str(),
                   output_ms,
                   pool ? (" (" + std::to_string(pool->max_threads()) + " threads)").c_str() : "");
    }
  }
  if (o->command == "check" && o->json) {
    json.EndArray();
    json.Key("errors");
    json.Uint64(total_errors);
    json.EndObject();
    std::cout << json_buf.GetString() << '\n';
  }
  // Only check counts errors.
  if (unreadable) return k_exit_usage;
  return total_errors > 0 ? k_exit_errors : k_exit_ok;
}
