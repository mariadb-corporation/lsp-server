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

#include "mdbls/outline.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <bitset>
#include <cctype>
#include <functional>
#include <optional>
#include <set>

#include "mdbls/lsp/json_position.h"
#include "mdbls/navigation.h"
#include "mdbparse.h"
#include "text_util.h"

namespace mdbls {

namespace {

// Lines as the banner grammar has them: a line ends at "\n", "\r\n" or a
// lone "\r" (msm reads scripts in text mode), as in LSP positions.
bool is_break(char c) { return c == '\n' || c == '\r'; }
uint32_t banner_line_end(std::string_view text, uint32_t at) {
  while (at < text.size() && !is_break(text[at])) ++at;
  return at;
}
uint32_t banner_next_line(std::string_view text, uint32_t at) {
  at = banner_line_end(text, at);
  if (at == text.size()) return at;
  return text.substr(at, 2) == "\r\n" ? at + 2 : at + 1;
}
// The start of the line above the one starting at `at` (> 0).
uint32_t banner_line_above(std::string_view text, uint32_t at) {
  uint32_t p = at - 1;  // its line break
  if (text[p] == '\n' && p > 0 && text[p - 1] == '\r') --p;
  while (p > 0 && !is_break(text[p - 1])) --p;
  return p;
}

// Whether the line starting at `at` is a `--` comment of a comment-only
// statement of `index`: not SQL, a string or a statement's body, and not in
// a block comment (the splitter keeps a run of comments, a block comment and
// the lines after it, in one statement).
bool is_line_comment(std::string_view text, const Statement_index &index, uint32_t at) {
  if (text.substr(at, 2) != "--") return false;
  const auto &st = index.statements();
  const size_t k = index.find(at);
  if (k >= st.size() || st[k].kind != Statement_kind::comment || st[k].begin > at) return false;
  size_t p = st[k].begin;
  while (p < at) {
    if (text.substr(p, 2) == "/*") {
      const size_t q = text.find("*/", p + 2);
      if (q == std::string_view::npos || q + 2 > at) return false;
      p = q + 2;
    } else if (text[p] == '#' || text.substr(p, 2) == "--") {
      p = text.find_first_of("\r\n", p);  // before `at`, which starts a line
    } else if (std::isspace(static_cast<unsigned char>(text[p]))) {
      ++p;
    } else {
      // Text after a lone "\r" that ended a `--` comment: the splitter ends
      // one at "\n" only, so this "comment" statement holds SQL (a string
      // or a body, say) in which the line is.
      return false;
    }
  }
  return p == at;
}

// The first and last line of a banner: `-- ` and one or more `#`, then
// nothing but blanks.
bool is_hash_rule(std::string_view line) {
  if (!line.starts_with("-- #")) return false;
  size_t p = 3;
  while (p < line.size() && line[p] == '#') ++p;
  return trim(line.substr(p)).empty();
}

// A banner's description line: `--`, then a blank or the end of the line.
bool is_description_line(std::string_view line) {
  return line.starts_with("--") && (line.size() == 2 || line[2] == ' ' || line[2] == '\t');
}

// The section banners of `text` (msm_plugin's docs/script-format.md),
// source 0: each line a `--` comment at column 0 (is_line_comment), so a
// banner-shaped text in a string literal, a block comment or a routine body
// is none.  Found from the marker lines, so a text without them costs one
// search.
std::vector<Section> find_sections(std::string_view text, const Statement_index &index) {
  std::vector<Section> out;
  auto line_at = [&](uint32_t at) { return text.substr(at, banner_line_end(text, at) - at); };
  auto next = [&](uint32_t at) { return banner_next_line(text, at); };
  auto is_comment = [&](uint32_t at) { return at < text.size() && is_line_comment(text, index, at); };
  for (size_t m = text.find(k_msm_marker); m != std::string_view::npos; m = text.find(k_msm_marker, m + 1)) {
    const auto at = static_cast<uint32_t>(m);
    if (at == 0 || !is_break(text[at - 1])) continue;  // not at column 0, or no line above
    const uint32_t first = banner_line_above(text, at);
    if (!out.empty() && first < out.back().body_begin) continue;  // the last line of the one before
    const auto marker = msm_marker(line_at(at));
    if (!marker || !is_hash_rule(line_at(first)) || !is_comment(first) || !is_comment(at)) continue;
    uint32_t last = next(at);
    while (is_comment(last) && is_description_line(line_at(last)) && !is_hash_rule(line_at(last))) last = next(last);
    if (!is_comment(last) || !is_hash_rule(line_at(last))) continue;
    out.push_back({std::string(marker->id), std::string(marker->title), first, next(last), 0});
  }
  return out;
}

// Appends the sections `found` of one file, `source` (0 the script, k
// includes[k - 1], which is `include`), with a note on each whose id an
// earlier one of the file has.  The note's position is its `start`; only
// an included file's note starts with "FILE:LINE: ", as every included
// note does, which schema_edit's self-check (note_key) strips before it
// compares messages before and after an edit.
void add_file_sections(Outline &out, std::vector<Section> found, uint32_t source, const Source_include *include) {
  std::bitset<1000> seen;  // ids are three digits
  for (Section &s : found) {
    s.source = source;
    const size_t id = static_cast<size_t>(std::stoi(s.id));
    if (seen.test(id)) {
      std::string message = "MSM Section " + s.id + " appears more than once; a file's section ids are unique";
      if (include != nullptr) message = source_location(*include, s.begin) + ": " + message;
      out.notes.push_back({s.begin, Note_kind::duplicate_section, false, std::move(message), source});
    }
    seen.set(id);
    out.sections.push_back(std::move(s));
  }
}

// Puts notes [from, end) where they stand among those before them, which
// are in script order, a note from an include where its directive stands
// (as fold_outline() and fold_expanded() leave a build_outline()'s notes;
// not a workspace outline's, whose sources are files).
void merge_notes(Outline &out, size_t from, const std::vector<Source_include> &includes) {
  if (from == out.notes.size()) return;
  auto at = [&](const Note &n) {
    return n.source > 0 && n.source <= includes.size() ? includes[n.source - 1].directive.statement.begin : n.at;
  };
  auto before = [&](const Note &a, const Note &b) { return at(a) < at(b); };
  const auto mid = out.notes.begin() + static_cast<std::ptrdiff_t>(from);
  std::stable_sort(mid, out.notes.end(), before);
  std::inplace_merge(out.notes.begin(), mid, out.notes.end(), before);
}

}  // namespace

Outline build_outline(std::string_view text, const Statement_index &index, Parser_pool &pool,
                      const Outline_options &options) {
  Outline out;
  out.catalog.set_current_schema(options.schema);
  fold_outline(out, text, index, pool, options, 0);
  const size_t first_note = out.notes.size();
  add_file_sections(out, find_sections(text, index), 0, nullptr);
  merge_notes(out, first_note, {});
  return out;
}

void fold_outline(Outline &out, std::string_view text, const Statement_index &index,
                  Parser_pool &pool, const Outline_options &options, uint32_t source) {
  const auto &stmts = index.statements();
  std::vector<size_t> ddl;
  for (size_t i = 0; i < stmts.size(); ++i) {
    if (stmts[i].kind == Statement_kind::sql && may_change_catalog(index.text_of(text, stmts[i]))) {
      ddl.push_back(i);
    }
  }

  // Parse in parallel; fold in file order afterwards.
  struct Parsed {
    bool accepted = false;
    bool unsupported = false;
    Syntax_tree tree;
  };
  std::vector<Parsed> parsed(ddl.size());
  constexpr size_t k_per_job = 64;
  const size_t n_jobs = (ddl.size() + k_per_job - 1) / k_per_job;
  pool.run_all(options.priority, n_jobs, [&](size_t job, Parser_cache &cache) {
    const size_t from = job * k_per_job;
    const size_t to = std::min(ddl.size(), from + k_per_job);
    for (size_t k = from; k < to; ++k) {
      const Statement &s = stmts[ddl[k]];
      mdbp_parser *p = cache.get(index.modes()[s.mode].mode, options.version_id, true);
      if (p == nullptr) {
        parsed[k].unsupported = true;
        continue;
      }
      const auto sql = index.text_of(text, s);
      mdbp_result r;
      if (mdbp_parse_sql(p, sql.data(), sql.size(), &r) == MDBP_OK && r.accepted) {
        parsed[k].accepted = true;
        parsed[k].tree = Syntax_tree::build(p, r, s.begin);
      }
    }
  });

  out.catalog.set_source(source);
  out.ddl_statements += ddl.size();
  const size_t old_notes = out.catalog.notes().size();
  const size_t first_note = out.notes.size();
  for (size_t k = 0; k < ddl.size(); ++k) {
    const uint32_t at = stmts[ddl[k]].begin;
    if (parsed[k].unsupported) {
      out.notes.push_back({at, Note_kind::unsupported_sql_mode, false,
                           "not read: sql_mode " + index.modes()[stmts[ddl[k]].mode].mode +
                               " is not supported",
                           source});
    } else if (!parsed[k].accepted) {
      out.notes.push_back(
          {at, Note_kind::syntax_error, false, "not read: the statement has a syntax error", source});
    } else if (out.catalog.apply(parsed[k].tree, text, index.modes()[stmts[ddl[k]].mode].bits)) {
      ++out.applied;
    }
  }
  for (size_t k = old_notes; k < out.catalog.notes().size(); ++k) {
    out.notes.push_back(out.catalog.notes()[k]);
  }
  std::sort(out.notes.begin() + static_cast<std::ptrdiff_t>(first_note), out.notes.end(),
            [](const Note &a, const Note &b) { return a.at < b.at; });
}

namespace {

// fold_outline() of an expanded text, with its index.
void fold_expanded(Outline &out, const Source_expansion &e, const Statement_index &index,
                   Parser_pool &pool, const Outline_options &options, uint32_t source,
                   const std::vector<uint32_t> &include_sources) {
  // Origins of this fold are marked, then mapped back.
  constexpr uint32_t k_pending = UINT32_MAX;
  const size_t first_note = out.notes.size();
  fold_outline(out, e.text, index, pool, options, k_pending);

  auto to_source = [&](uint32_t s) { return s == 0 ? source : include_sources[s - 1]; };
  out.catalog.for_each_origin([&](Origin &o) {
    if (o.source != k_pending) return;
    const auto statement = e.map(o.statement);
    const auto name = e.map(o.name);
    o.statement = statement.range;
    o.name = name.source == statement.source ? name.range : statement.range;
    o.source = to_source(statement.source);
  });

  // The notes keep their order in the script: a note from an include sorts
  // where its directive stands.
  std::vector<std::pair<uint32_t, size_t>> order;  // (script offset, note)
  for (size_t k = first_note; k < out.notes.size(); ++k) {
    Note &n = out.notes[k];
    const auto loc = e.map(n.at);
    n.at = loc.offset;
    n.source = to_source(loc.source);
    uint32_t script_at = loc.offset;
    if (loc.source != 0) {
      const auto &inc = e.includes[loc.source - 1];
      n.message = source_location(inc, loc.offset) + ": " + n.message;
      script_at = inc.directive.statement.begin;
    }
    order.emplace_back(script_at, k);
  }
  for (size_t k = 0; k < e.includes.size(); ++k) {
    const auto &inc = e.includes[k];
    const uint32_t at = inc.directive.statement.begin;
    if (!inc.error.empty()) {
      order.emplace_back(at, out.notes.size());
      out.notes.push_back({at, Note_kind::include_unreadable, false, "not read: " + inc.error, source});
    }
    for (const auto &n : inc.nested) {
      order.emplace_back(at, out.notes.size());
      out.notes.push_back({n.statement.begin, Note_kind::include_nested, false,
                           source_location(inc, n.statement.begin) + ": SOURCE '" + n.file +
                               "' not expanded: msm expands one level only",
                           to_source(static_cast<uint32_t>(k + 1))});
    }
  }
  std::stable_sort(order.begin(), order.end(),
                   [](const auto &a, const auto &b) { return a.first < b.first; });
  std::vector<Note> sorted;
  sorted.reserve(order.size());
  for (const auto &[_, k] : order) sorted.push_back(std::move(out.notes[k]));
  std::move(sorted.begin(), sorted.end(), out.notes.begin() + static_cast<std::ptrdiff_t>(first_note));
}

// The including script's state where each include begins.
void set_contexts(Source_expansion &e, const Statement_index &index, const std::string &schema) {
  const auto &st = index.statements();
  if (st.empty()) return;
  const auto schemas = schemas_in_use(e.text, index, schema);
  for (const auto &seg : e.segments) {
    if (seg.source == 0) continue;
    auto &ctx = e.includes[seg.source - 1].context;
    if (ctx.known) continue;
    // The statement the included text begins in, else the first after it.
    const auto it = std::lower_bound(st.begin(), st.end(), seg.begin,
                                     [](const Statement &s, uint32_t o) { return s.end <= o; });
    const size_t i = it == st.end() ? st.size() - 1 : static_cast<size_t>(it - st.begin());
    const Statement &s = st[i];
    ctx.known = true;
    ctx.schema = schemas[i];
    ctx.sql_mode = index.modes()[s.mode].mode;
    const bool inside = s.begin < seg.begin && s.kind == Statement_kind::sql;
    const std::string &d = index.delimiters()[s.active_delimiter];
    ctx.delimiter = inside || d.empty() ? ";" : d;
  }
}

// The sections of the script and of each file it includes, from the
// banners of the expanded text by the file all their lines come from.  An
// included file counts once, whole: when its slice selects less, or it does
// not end in a line break, it is split on its own, with the script's state
// where it is first included.
void add_sections(Outline &out, const Source_expansion &e, const Statement_index &index,
                  const Index_options &index_options) {
  const size_t first_note = out.notes.size();
  std::vector<std::vector<Section>> found(e.includes.size() + 1);
  for (Section &s : find_sections(e.text, index)) {
    const uint32_t length = s.body_begin - s.begin;
    const auto first = e.map(s.begin);
    const auto last = e.map(s.body_begin - 1);
    if (first.source != last.source || last.offset - first.offset != length - 1) continue;
    s.begin = first.offset;
    s.body_begin = first.offset + length;
    found[first.source].push_back(std::move(s));
  }
  add_file_sections(out, std::move(found[0]), 0, nullptr);
  std::set<std::string> done;
  for (size_t k = 0; k < e.includes.size(); ++k) {
    const auto &inc = e.includes[k];
    if (!inc.read || !done.insert(inc.path).second) continue;
    std::vector<Section> sections;
    // A whole file that ends in "\n".  One without has the directive's
    // line break after it in the expanded text, the script's
    // (expand_sources), so a banner closing the file would map partly to
    // the script there; one ending in a lone "\r" may be followed there by
    // a script line starting with "\n", the two then one line break.
    if (inc.selected.begin == 0 && inc.selected.end == inc.text.size() &&
        (inc.text.empty() || inc.text.back() == '\n')) {
      sections = std::move(found[k + 1]);
    } else {
      Index_options io = index_options;
      if (inc.context.known) {
        io.sql_mode = inc.context.sql_mode;
        io.delimiter = inc.context.delimiter;
      }
      sections = find_sections(inc.text, Statement_index::build(inc.text, io));
    }
    add_file_sections(out, std::move(sections), static_cast<uint32_t>(k + 1), &inc);
  }
  merge_notes(out, first_note, e.includes);
}

}  // namespace

void fold_outline(Outline &out, const Source_expansion &e, Parser_pool &pool,
                  const Index_options &index_options, const Outline_options &options,
                  uint32_t source, const std::vector<uint32_t> &include_sources) {
  const auto index = Statement_index::build_parallel(e.text, index_options, 0);
  fold_expanded(out, e, index, pool, options, source, include_sources);
}

Outline build_outline(Source_expansion expansion, Parser_pool &pool,
                      const Index_options &index_options, const Outline_options &options) {
  Outline out;
  out.catalog.set_current_schema(options.schema);
  std::vector<uint32_t> sources(expansion.includes.size());
  for (size_t k = 0; k < sources.size(); ++k) sources[k] = static_cast<uint32_t>(k + 1);
  auto index = std::make_shared<const Statement_index>(
      Statement_index::build_parallel(expansion.text, index_options, 0));
  fold_expanded(out, expansion, *index, pool, options, 0, sources);
  set_contexts(expansion, *index, options.schema);
  add_sections(out, expansion, *index, index_options);
  auto expanded = std::make_shared<Outline::Expanded>();
  expanded->text = std::move(expansion.text);
  expanded->segments = std::move(expansion.segments);
  expanded->index = std::move(index);
  out.expanded = std::move(expanded);
  out.includes = std::move(expansion.includes);
  return out;
}

namespace {

using Writer = rapidjson::Writer<rapidjson::StringBuffer>;

class Json_outline {
 public:
  Json_outline(Writer &w, std::string_view text, const Line_map &lines,
               const std::vector<Source_include> &includes)
      : w_(w), text_(text), lines_(lines), includes_(includes) {}

  void str(const char *key, const std::string &v) {
    w_.Key(key);
    w_.String(v.data(), static_cast<rapidjson::SizeType>(v.size()));
  }
  void opt_str(const char *key, const std::optional<std::string> &v) {
    w_.Key(key);
    if (v) {
      w_.String(v->data(), static_cast<rapidjson::SizeType>(v->size()));
    } else {
      w_.Null();
    }
  }
  void str_or_null(const char *key, const std::string &v) {
    w_.Key(key);
    if (v.empty()) {
      w_.Null();
    } else {
      w_.String(v.data(), static_cast<rapidjson::SizeType>(v.size()));
    }
  }
  void strings(const char *key, const std::vector<std::string> &v) {
    w_.Key(key);
    w_.StartArray();
    for (const auto &s : v) w_.String(s.data(), static_cast<rapidjson::SizeType>(s.size()));
    w_.EndArray();
  }
  void position(uint32_t off) { lsp::write_position(w_, lines_.position(text_, off)); }
  void range(const char *key, Range r) {
    w_.Key(key);
    lsp::write_range(w_, text_, lines_, r.begin, r.end);
  }
  // An object from an included file: `source` is its index in `includes`,
  // its ranges are positions in that file.
  void origin(const Origin &o) {
    if (included(o.source)) {
      w_.Key("source");
      w_.Uint(o.source - 1);
    }
    w_.Key("range");
    source_range(o, o.statement);
    w_.Key("selection_range");
    source_range(o, o.name);
  }
  bool included(uint32_t source) const { return source > 0 && source <= includes_.size(); }
  // `r`, a range in the file of `source`.
  void source_range(uint32_t source, Range r) {
    if (included(source)) {
      const auto &inc = includes_[source - 1];
      lsp::write_range(w_, inc.text, inc.lines, r.begin, r.end);
    } else {
      lsp::write_range(w_, text_, lines_, r.begin, r.end);
    }
  }
  void source_range(const Origin &o, Range r) { source_range(o.source, r); }
  // The size of the file of `source`.
  size_t file_size(uint32_t source) const {
    return included(source) ? includes_[source - 1].text.size() : text_.size();
  }
  void options(const std::vector<std::pair<std::string, std::string>> &opts) {
    w_.Key("options");
    w_.StartObject();
    for (const auto &[k, v] : opts) str(k.c_str(), v);
    w_.EndObject();
  }
  void opt_bool(const char *key, const std::optional<bool> &v) {
    w_.Key(key);
    if (v) {
      w_.Bool(*v);
    } else {
      w_.Null();
    }
  }
  void opt_uint(const char *key, const std::optional<uint64_t> &v) {
    w_.Key(key);
    if (v) {
      w_.Uint64(*v);
    } else {
      w_.Null();
    }
  }
  void boolean(const char *key, bool v) {
    w_.Key(key);
    w_.Bool(v);
  }
  // `more` writes further members of each object.
  void named(const char *key, const std::vector<Named_object> &v,
             const std::function<void(const Named_object &)> &more = {}) {
    w_.Key(key);
    w_.StartArray();
    for (const auto &o : v) {
      w_.StartObject();
      str("name", o.name);
      origin(o.origin);
      if (more) more(o);
      w_.EndObject();
    }
    w_.EndArray();
  }

  void table(const Table &t) {
    w_.StartObject();
    str("name", t.name);
    w_.Key("temporary");
    w_.Bool(t.temporary);
    origin(t.origin);
    options(t.options);
    w_.Key("columns");
    w_.StartArray();
    for (const auto &c : t.columns) {
      w_.StartObject();
      str("name", c.name);
      str("type", c.type);
      w_.Key("nullable");
      w_.Bool(c.nullable);
      opt_str("default", c.default_value);
      w_.Key("auto_increment");
      w_.Bool(c.auto_increment);
      opt_str("comment", c.comment);
      opt_str("collation", c.collation);
      opt_str("generated", c.generated);
      opt_str("charset", c.charset);
      opt_str("on_update", c.on_update);
      boolean("invisible", c.invisible);
      opt_str("generated_storage", c.generated_storage);
      opt_str("generated_row", c.generated_row);
      opt_bool("system_versioning", c.system_versioning);
      opt_str("column_type", c.column_type);
      options(c.options);
      origin(c.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("indexes");
    w_.StartArray();
    for (const auto &i : t.indexes) {
      w_.StartObject();
      str_or_null("name", i.name);
      str("kind", i.kind);
      strings("columns", i.columns());
      w_.Key("key_parts");
      w_.StartArray();
      for (const auto &kp : i.key_parts) {
        w_.StartObject();
        str("column", kp.column);
        opt_uint("length", kp.length);
        str_or_null("order", kp.order);
        opt_str("expression", kp.expression);
        w_.EndObject();
      }
      w_.EndArray();
      str_or_null("using", i.using_);
      opt_str("comment", i.comment);
      boolean("ignored", i.ignored);
      str_or_null("without_overlaps", i.without_overlaps);
      options(i.options);
      origin(i.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("foreign_keys");
    w_.StartArray();
    for (const auto &f : t.foreign_keys) {
      w_.StartObject();
      str_or_null("name", f.name);
      strings("columns", f.columns);
      w_.Key("references");
      w_.StartObject();
      str_or_null("schema", f.ref_schema);
      str("table", f.ref_table);
      strings("columns", f.ref_columns);
      w_.EndObject();
      str_or_null("on_delete", f.on_delete);
      str_or_null("on_update", f.on_update);
      str_or_null("index_name", f.index_name);
      str_or_null("match", f.match);
      origin(f.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("checks");
    w_.StartArray();
    for (const auto &c : t.checks) {
      w_.StartObject();
      str_or_null("name", c.name);
      str("expression", c.expression);
      str_or_null("column", c.column);
      origin(c.origin);
      w_.EndObject();
    }
    w_.EndArray();
    str_or_null("partitioning", t.partitioning);
    boolean("system_versioning", t.system_versioning);
    w_.Key("periods");
    w_.StartArray();
    for (const auto &p : t.periods) {
      w_.StartObject();
      str("name", p.name);
      str("start", p.start);
      str("end", p.end);
      w_.EndObject();
    }
    w_.EndArray();
    w_.EndObject();
  }

  void schema(const Schema &s) {
    w_.StartObject();
    str_or_null("name", s.name);
    w_.Key("declared");
    w_.Bool(s.declared);
    if (s.declared) origin(s.origin);
    options(s.options);
    w_.Key("tables");
    w_.StartArray();
    for (const auto &t : s.tables) table(t);
    w_.EndArray();
    w_.Key("views");
    w_.StartArray();
    for (const auto &v : s.views) {
      w_.StartObject();
      str("name", v.name);
      strings("columns", v.columns);
      str("definition", v.definition);
      str_or_null("algorithm", v.algorithm);
      str_or_null("security", v.security);
      str_or_null("definer", v.definer);
      str_or_null("check_option", v.check_option);
      w_.Key("reads");
      if (!v.reads) {
        w_.Null();
      } else {
        w_.StartArray();
        for (const auto &r : *v.reads) {
          w_.StartObject();
          str("kind", r.kind);
          str_or_null("schema", r.schema);
          str("name", r.name);
          w_.EndObject();
        }
        w_.EndArray();
      }
      origin(v.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("routines");
    w_.StartArray();
    for (const auto &r : s.routines) {
      w_.StartObject();
      str("name", r.name);
      str("kind", r.kind);
      w_.Key("parameters");
      w_.StartArray();
      for (const auto &p : r.parameters) {
        w_.StartObject();
        str_or_null("mode", p.mode);
        str("name", p.name);
        str("type", p.type);
        opt_str("column_type", p.column_type);
        w_.EndObject();
      }
      w_.EndArray();
      str_or_null("returns", r.returns);
      opt_str("returns_column_type", r.returns_column_type);
      opt_str("body", r.body);
      opt_bool("deterministic", r.deterministic);
      str_or_null("data_access", r.data_access);
      str_or_null("security", r.security);
      str_or_null("definer", r.definer);
      opt_str("comment", r.comment);
      boolean("aggregate", r.aggregate);
      opt_str("soname", r.soname);
      origin(r.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("triggers");
    w_.StartArray();
    for (const auto &t : s.triggers) {
      w_.StartObject();
      str("name", t.name);
      str("timing", t.timing);
      str("events", t.events);
      str("table", t.table);
      str("body", t.body);
      w_.Key("order");
      if (t.order_kind.empty()) {
        w_.Null();
      } else {
        w_.StartObject();
        str("kind", t.order_kind);
        str("trigger", t.order_trigger);
        w_.EndObject();
      }
      str_or_null("definer", t.definer);
      strings("update_columns", t.update_columns);
      origin(t.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("events");
    w_.StartArray();
    for (const auto &e : s.events) {
      w_.StartObject();
      str("name", e.name);
      str_or_null("schedule", e.schedule);
      opt_bool("on_completion_preserve", e.on_completion_preserve);
      str_or_null("status", e.status);
      opt_str("comment", e.comment);
      str_or_null("body", e.body);
      str_or_null("definer", e.definer);
      origin(e.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.Key("sequences");
    w_.StartArray();
    for (const auto &q : s.sequences) {
      w_.StartObject();
      str("name", q.name);
      str_or_null("type", q.type);
      str_or_null("start", q.start);
      str_or_null("increment", q.increment);
      str_or_null("minvalue", q.minvalue);
      str_or_null("maxvalue", q.maxvalue);
      str_or_null("cache", q.cache);
      opt_bool("cycle", q.cycle);
      options(q.options);
      origin(q.origin);
      w_.EndObject();
    }
    w_.EndArray();
    w_.EndObject();
  }

  void rest(const Catalog &c) {
    w_.Key("rest");
    w_.StartObject();
    w_.Key("services");
    w_.StartArray();
    for (const auto &svc : c.rest_services()) {
      w_.StartObject();
      str("path", svc.name.path);
      w_.Key("declared");
      w_.Bool(svc.declared);
      origin(svc.origin);
      rest_service_settings(svc);
      rest_statements(c.rest_statements(svc));
      w_.Key("schemas");
      w_.StartArray();
      for (const auto &sch : svc.schemas) {
        w_.StartObject();
        str("path", sch.path);
        str_or_null("schema", sch.schema);
        w_.Key("declared");
        w_.Bool(sch.declared);
        origin(sch.origin);
        rest_schema_settings(sch.settings);
        rest_statements(c.rest_statements(svc, sch));
        w_.Key("objects");
        w_.StartArray();
        for (const auto &o : sch.objects) {
          w_.StartObject();
          str("kind", o.kind);
          str("path", o.path);
          str("object", o.object);
          str_or_null("object_schema", o.object_schema);
          str("object_name", o.object_name);
          origin(o.origin);
          rest_object_details(o);
          rest_statements(c.rest_statements(svc, sch, o));
          w_.EndObject();
        }
        w_.EndArray();
        w_.EndObject();
      }
      w_.EndArray();
      named("content_sets", svc.content_sets,
            [&](const Named_object &cs) { rest_statements(c.rest_content_set_statements(svc, cs)); });
      named("auth_apps", svc.auth_apps);
      w_.EndObject();
    }
    w_.EndArray();
    named("auth_apps", c.rest_auth_apps());
    named("roles", c.rest_roles());
    named("users", c.rest_users());
    w_.EndObject();
  }

 private:
  // JSON text the catalog built (OPTIONS, METADATA, JSON SCHEMA), or null.
  void raw_json(const char *key, const std::optional<std::string> &v) {
    w_.Key(key);
    if (v) {
      w_.RawValue(v->data(), v->size(), rapidjson::kObjectType);  // the type is not checked
    } else {
      w_.Null();
    }
  }
  void rest_fields(const std::vector<Rest_field> &fields) {
    w_.StartArray();
    for (const auto &f : fields) {
      w_.StartObject();
      str("name", f.name);
      opt_str("column", f.column);
      w_.Key("reference");
      if (f.reference) {
        w_.StartObject();
        opt_str("schema", f.reference->schema);
        str("table", f.reference->table);
        w_.Key("fields");
        rest_fields(f.reference->fields);
        w_.EndObject();
      } else {
        w_.Null();
      }
      strings("options", f.options);
      opt_str("datatype", f.datatype);
      raw_json("json_schema", f.json_schema);
      w_.EndObject();
    }
    w_.EndArray();
  }
  void rest_field_set(const Rest_field_set &s) {
    w_.StartObject();
    opt_str("name", s.name);
    w_.Key("fields");
    rest_fields(s.fields);
    w_.EndObject();
  }
  // Feature rest_object_details.
  void rest_object_details(const Rest_object &o) {
    opt_str("class", o.class_name);
    strings("crud", o.crud);
    w_.Key("fields");
    if (o.fields) rest_fields(*o.fields); else w_.Null();
    w_.Key("parameters");
    if (o.parameters) rest_field_set(*o.parameters); else w_.Null();
    w_.Key("results");
    w_.StartArray();
    for (const auto &r : o.results) rest_field_set(r);
    w_.EndArray();
    const Rest_settings &s = o.settings;
    access_settings(s);
    opt_str("media_type", s.media_type);
    boolean("media_type_autodetect", s.media_type_autodetect);
    opt_str("format", s.format);
    opt_str("auth_procedure", s.auth_procedure);
    raw_json("cache_ttl", s.cache_ttl);  // feature rest_cache
    json_settings(s);
    boolean("force", o.force);
  }
  void json_settings(const Rest_settings &s) {
    raw_json("options", s.options);
    boolean("merge_options", s.merge_options);
    raw_json("metadata", s.metadata);
  }
  // Feature rest_statements: every statement about a REST item.
  void rest_statements(const std::vector<Rest_statement> &statements) {
    w_.Key("statements");
    w_.StartArray();
    for (const auto &s : statements) {
      w_.StartObject();
      str("kind", s.kind);
      origin(s.origin);
      w_.Key("leading_comments");
      // Mapped out of an expanded text, the comments above a statement may
      // lie in another file (above an include directive): none then.
      if (s.leading_comments && s.leading_comments->source == s.origin.source) {
        source_range(*s.leading_comments, s.leading_comments->statement);
      } else {
        w_.Null();
      }
      boolean("shared", s.shared);
      boolean("auth_apps_only", s.auth_apps_only);
      w_.EndObject();
    }
    w_.EndArray();
  }
  // Feature rest_settings.
  void rest_service_settings(const Rest_service &svc) {
    const Rest_settings &s = svc.settings;
    str("request_path", svc.name.request_path);
    strings("developers", svc.name.developers);
    std::optional<bool> enabled;
    if (s.enabled) enabled = *s.enabled == "ENABLED";
    opt_bool("enabled", enabled);
    opt_bool("published", s.published);
    opt_str("protocol", s.protocol);
    opt_str("comment", s.comment);
    opt_str("auth_path", s.auth_path);
    opt_str("auth_redirection", s.auth_redirection);
    opt_str("auth_validation", s.auth_validation);
    opt_str("auth_page_content", s.auth_page_content);
    json_settings(s);
  }
  // The settings schemas and objects share, but options and metadata.
  void access_settings(const Rest_settings &s) {
    opt_str("enabled", s.enabled);
    opt_bool("requires_auth", s.requires_auth);
    opt_uint("items_per_page", s.items_per_page);
    opt_str("comment", s.comment);
  }
  void rest_schema_settings(const Rest_settings &s) {
    access_settings(s);
    json_settings(s);
  }

  Writer &w_;
  std::string_view text_;
  const Line_map &lines_;
  const std::vector<Source_include> &includes_;
};

}  // namespace

const std::vector<const char *> &outline_features() {
  static const std::vector<const char *> features = {
      "column_types",         // columns[].column_type, parameters[].column_type, returns_column_type
      "view_reads",           // views[].reads
      "rest_auth_app_links",  // rest.services[].auth_apps, ALTER REST SERVICE
      "rest_cache",           // a REST object's cache_ttl, ITEMS PER PAGE DEFAULT
      "rest_current_schema",  // USE REST SCHEMA, the shell's current service and schema
      "rest_declared",        // rest.services[].declared, rest.services[].schemas[].declared
      "rest_drop_for_database",  // DROP REST SCHEMA ... FOR DATABASE db
      "rest_object_details",  // a REST object's data mapping, PARAMETERS/RESULT, options
      "rest_settings",        // REST services' and schemas' settings, ALTER REST SCHEMA
      "rest_statements",      // every statement of each REST service, schema, object, content set
      "sections",             // sections: MSM section banners of the script and its includes
  };
  return features;
}

std::string outline_features_json() {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  w.Key("format");
  w.Int(1);
  w.Key("features");
  w.StartArray();
  for (const char *f : outline_features()) w.String(f);
  w.EndArray();
  w.EndObject();
  return buf.GetString();
}

std::string outline_json(const Outline &outline, std::string_view text, const Line_map &lines,
                         std::string_view file) {
  rapidjson::StringBuffer buf;
  Writer w(buf);
  Json_outline j(w, text, lines, outline.includes);
  w.StartObject();
  w.Key("format");
  w.Uint(1);
  if (!file.empty()) j.str("file", std::string(file));
  w.Key("schemas");
  w.StartArray();
  for (const auto &s : outline.catalog.schemas()) {
    if (!s.declared && s.empty()) continue;  // a schema only named by USE
    j.schema(s);
  }
  w.EndArray();
  j.rest(outline.catalog);
  if (!outline.includes.empty()) {
    // The files SOURCE directives include, in order.
    w.Key("includes");
    w.StartArray();
    for (const auto &inc : outline.includes) {
      const auto &d = inc.directive;
      w.StartObject();
      j.str_or_null("file", inc.path);
      j.range("range", d.statement);
      j.str_or_null("slice", d.slice.end > d.slice.begin
                                 ? std::string(text.substr(d.slice.begin, d.slice.end - d.slice.begin))
                                 : std::string());
      if (!inc.error.empty()) j.str("error", inc.error);
      w.EndObject();
    }
    w.EndArray();
  }
  // MSM section banners (feature `sections`).
  w.Key("sections");
  w.StartArray();
  for (size_t k = 0; k < outline.sections.size(); ++k) {
    const Section &s = outline.sections[k];
    const uint32_t end = section_end(outline.sections, k, j.file_size(s.source));
    w.StartObject();
    j.str("id", s.id);
    j.str("title", s.title);
    if (j.included(s.source)) {
      w.Key("source");
      w.Uint(s.source - 1);
    }
    w.Key("range");
    j.source_range(s.source, {s.begin, end});
    w.Key("body_range");
    j.source_range(s.source, {s.body_begin, end});
    w.EndObject();
  }
  w.EndArray();
  w.Key("statements");
  w.StartObject();
  w.Key("ddl");
  w.Uint64(outline.ddl_statements);
  w.Key("applied");
  w.Uint64(outline.applied);
  w.EndObject();
  w.Key("notes");
  w.StartArray();
  for (const Note &n : outline.notes) {
    w.StartObject();
    j.str("kind", to_string(n.kind));
    w.Key("applied");
    w.Bool(n.applied);
    if (n.source > 0 && n.source <= outline.includes.size()) {
      const auto &inc = outline.includes[n.source - 1];
      w.Key("source");
      w.Uint(n.source - 1);
      w.Key("start");
      lsp::write_position(w, inc.lines.position(inc.text, n.at));
    } else {
      w.Key("start");
      j.position(n.at);
    }
    j.str("message", n.message);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return buf.GetString();
}

}  // namespace mdbls
