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

#include "mdbls/source_include.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>

#include "mdbls/workspace_catalog.h"

namespace mdbls {

namespace fs = std::filesystem;

namespace {

// Python's \s, ASCII only.
bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

size_t skip_spaces(std::string_view t, size_t p) {
  while (p < t.size() && is_space(t[p])) ++p;
  return p;
}

// `(?:ln)?-?\d*` at `p`; returns the end.
size_t skip_bound(std::string_view t, size_t p) {
  if (t.substr(p, 2) == "ln") p += 2;
  if (p < t.size() && t[p] == '-') ++p;
  while (p < t.size() && is_digit(t[p])) ++p;
  return p;
}

// `\s*(?:\[\s*B\s*:\s*B\s*\])?\s*;[^\n]*(?:\n|\Z)` after the closing quote.
bool match_tail(std::string_view t, size_t p, Source_directive *d) {
  p = skip_spaces(t, p);
  d->slice = {};
  d->start.clear();
  d->end.clear();
  if (p < t.size() && t[p] == '[') {
    const size_t open = p;
    p = skip_spaces(t, p + 1);
    const size_t start_end = skip_bound(t, p);
    d->start = t.substr(p, start_end - p);
    p = skip_spaces(t, start_end);
    if (p >= t.size() || t[p] != ':') return false;
    p = skip_spaces(t, p + 1);
    const size_t end_end = skip_bound(t, p);
    d->end = t.substr(p, end_end - p);
    p = skip_spaces(t, end_end);
    if (p >= t.size() || t[p] != ']') return false;
    d->slice = {static_cast<uint32_t>(open), static_cast<uint32_t>(p + 1)};
    p = skip_spaces(t, p + 1);
  }
  if (p >= t.size() || t[p] != ';') return false;
  d->statement.end = static_cast<uint32_t>(p + 1);
  // The rest of the line and its break ("\r\n" and a lone "\r" are one "\n"
  // to msm, which reads in text mode).
  while (p < t.size() && t[p] != '\n' && t[p] != '\r') ++p;
  if (p < t.size()) p += (t[p] == '\r' && p + 1 < t.size() && t[p + 1] == '\n') ? 2 : 1;
  d->line.end = static_cast<uint32_t>(p);
  return true;
}

// A directive whose `SOURCE` is at `at`, its line beginning at `line_begin`.
std::optional<Source_directive> match_at(std::string_view t, size_t line_begin, size_t at) {
  Source_directive d;
  d.line.begin = static_cast<uint32_t>(line_begin);
  d.statement.begin = static_cast<uint32_t>(at);
  size_t p = at + 6;
  const size_t q = skip_spaces(t, p);
  if (q == p || q >= t.size() || (t[q] != '\'' && t[q] != '"')) return std::nullopt;
  const char quote = t[q];
  const size_t path_begin = q + 1;
  // The path is the shortest one the rest of the directive matches after.
  for (size_t close = path_begin; close < t.size(); ++close) {
    const char c = t[close];
    if (c == '\n' || c == '\r') break;
    if (c != quote) continue;
    if (match_tail(t, close + 1, &d)) {
      d.path = {static_cast<uint32_t>(path_begin), static_cast<uint32_t>(close)};
      d.file = t.substr(path_begin, close - path_begin);
      return d;
    }
  }
  return std::nullopt;
}

// The byte offset of each line's start, as msm's line numbers count lines:
// a break is "\n", "\r\n" or a lone "\r", and a last line without one counts.
std::vector<uint32_t> line_starts(std::string_view t) {
  std::vector<uint32_t> out{0};
  for (size_t p = 0; p < t.size(); ++p) {
    if (t[p] == '\r' && p + 1 < t.size() && t[p + 1] == '\n') ++p;
    if (t[p] == '\n' || t[p] == '\r') out.push_back(static_cast<uint32_t>(p + 1));
  }
  if (out.back() != t.size()) out.push_back(static_cast<uint32_t>(t.size()));
  return out;
}

// Whether byte `p` starts a character as msm counts them: a code point,
// with "\r\n" one.
bool starts_character(std::string_view t, size_t p) {
  const auto c = static_cast<unsigned char>(t[p]);
  if ((c & 0xC0) == 0x80) return false;
  return !(c == '\n' && p > 0 && t[p - 1] == '\r');
}

// The byte offset of character `n` (clamped to the text).
uint32_t character_offset(std::string_view t, int64_t n) {
  int64_t seen = 0;
  for (size_t p = 0; p < t.size(); ++p) {
    if (!starts_character(t, p)) continue;
    if (seen == n) return static_cast<uint32_t>(p);
    ++seen;
  }
  return static_cast<uint32_t>(t.size());
}

int64_t character_count(std::string_view t) {
  int64_t n = 0;
  for (size_t p = 0; p < t.size(); ++p) n += starts_character(t, p) ? 1 : 0;
  return n;
}

// "-12" -> -12, saturating far beyond any text size.
int64_t parse_number(std::string_view s) {
  const bool negative = !s.empty() && s[0] == '-';
  int64_t v = 0;
  for (const char c : s.substr(negative ? 1 : 0)) v = std::min<int64_t>(v * 10 + (c - '0'), 1LL << 40);
  return negative ? -v : v;
}

}  // namespace

std::vector<Source_directive> find_source_directives(std::string_view text) {
  return find_source_directives(text, 0, text.size());
}

std::vector<Source_directive> find_source_directives(std::string_view text, size_t from,
                                                     size_t to) {
  std::vector<Source_directive> out;
  // Only `SOURCE`s starting before `to` are looked for, so a statement's
  // search does not run over the rest of a dump.
  const std::string_view searched = text.substr(0, std::min(to + 5, text.size()));
  size_t last_end = 0;  // of the previous match: matches do not overlap
  for (;;) {
    const size_t at = searched.find("SOURCE", from);
    if (at >= to) break;
    size_t line_begin = at;
    while (line_begin > 0 && (text[line_begin - 1] == ' ' || text[line_begin - 1] == '\t'))
      --line_begin;
    const bool at_line_start =
        line_begin == 0 || text[line_begin - 1] == '\n' || text[line_begin - 1] == '\r';
    if (at_line_start && line_begin >= last_end) {
      if (auto d = match_at(text, line_begin, at)) {
        from = last_end = d->line.end;
        out.push_back(std::move(*d));
        continue;
      }
    }
    from = at + 1;
  }
  return out;
}

Source_slice slice_source(std::string_view text, std::string_view start, std::string_view end) {
  Source_slice out;
  std::vector<uint32_t> lines;  // made when a bound needs them
  int64_t characters = -1;
  // The byte offset a bound stands for; nullopt when it is empty.
  auto offset = [&](std::string_view bound, bool is_end) -> std::optional<uint32_t> {
    if (bound.empty()) return std::nullopt;
    const bool is_line = bound.substr(0, 2) == "ln";
    const auto number = is_line ? bound.substr(2) : bound;
    if (number.empty() || number == "-" || (is_line && parse_number(number) == 0)) {
      if (out.error.empty())
        out.error = "the slice bound `" + std::string(bound) +
                    "` is neither a character offset nor a line number (lines count from 1)";
      return std::nullopt;
    }
    const int64_t n = parse_number(number);
    if (is_line) {
      if (lines.empty()) lines = line_starts(text);
      const auto count = static_cast<int64_t>(lines.size()) - 1;
      // The first line taken, or the first after the slice.
      const int64_t index = is_end ? (n > 0 ? n : count + n + 1) : (n > 0 ? n - 1 : count + n);
      return lines[static_cast<size_t>(std::clamp<int64_t>(index, 0, count))];
    }
    if (characters < 0) characters = character_count(text);
    const int64_t index = std::clamp<int64_t>(n < 0 ? n + characters : n, 0, characters);
    return character_offset(text, index);
  };
  const auto begin = offset(start, false);
  const auto finish = offset(end, true);
  if (!out.error.empty()) return out;
  out.range.begin = begin.value_or(0);
  out.range.end = std::max(out.range.begin, finish.value_or(static_cast<uint32_t>(text.size())));
  return out;
}

std::optional<std::string> slice_bound_for(std::string_view text, std::string_view written,
                                           bool is_end, uint32_t offset) {
  if (offset > text.size()) return std::nullopt;
  if (written.empty()) {
    if (offset == (is_end ? text.size() : 0)) return std::string();
    return std::nullopt;
  }
  const bool is_line = written.substr(0, 2) == "ln";
  const auto number = is_line ? written.substr(2) : written;
  const bool negative = !number.empty() && number[0] == '-';
  if (is_line) {
    const auto lines = line_starts(text);
    const auto count = static_cast<int64_t>(lines.size()) - 1;
    const auto it = std::lower_bound(lines.begin(), lines.end(), offset);
    if (it == lines.end() || *it != offset) return std::nullopt;
    const auto index = static_cast<int64_t>(it - lines.begin());
    // The inverse of slice_source()'s line bounds.
    const int64_t n = is_end ? (negative ? index - count - 1 : index) : (negative ? index - count : index + 1);
    if (n == 0 || (negative && n > 0) || (!negative && n < 0)) return std::nullopt;
    return "ln" + std::to_string(n);
  }
  if (offset < text.size() && !starts_character(text, offset)) return std::nullopt;
  // A negative bound counts the characters after `offset`.
  const int64_t n = negative ? -character_count(text.substr(offset)) : character_count(text.substr(0, offset));
  if (negative && n == 0) {
    if (is_end) return std::string();
    return std::nullopt;
  }
  return std::to_string(n);
}

Source_expansion::Location map_source(const std::vector<Source_expansion::Segment> &segments,
                                      uint32_t offset) {
  if (segments.empty()) return {0, offset};
  auto it = std::upper_bound(segments.begin(), segments.end(), offset,
                             [](uint32_t o, const Source_expansion::Segment &s) { return o < s.begin; });
  if (it != segments.begin()) --it;
  return {it->source, it->source_begin + (offset - it->begin)};
}

Source_expansion::Located_range map_source(
    const std::vector<Source_expansion::Segment> &segments,
    const std::vector<Source_include> &includes, Range range) {
  const auto b = map_source(segments, range.begin);
  if (range.end <= range.begin) return {b.source, {b.offset, b.offset}};
  const auto e = map_source(segments, range.end - 1);
  if (e.source == b.source) return {b.source, {b.offset, e.offset + 1}};
  if (b.source > 0) return {b.source, {b.offset, includes[b.source - 1].selected.end}};
  // From the including text into an include: up to that include's directive.
  auto it = std::upper_bound(segments.begin(), segments.end(), range.begin,
                             [](uint32_t o, const Source_expansion::Segment &s) { return o < s.begin; });
  while (it != segments.end() && it->source == 0) ++it;
  const uint32_t stop =
      it == segments.end() ? b.offset : includes[it->source - 1].directive.statement.end;
  return {0, {b.offset, std::max(b.offset, stop)}};
}

std::optional<uint32_t> unmap_source(const std::vector<Source_expansion::Segment> &segments,
                                     uint32_t text_size, uint32_t source, uint32_t offset) {
  for (size_t k = 0; k < segments.size(); ++k) {
    const auto &seg = segments[k];
    if (seg.source != source || offset < seg.source_begin) continue;
    const uint32_t end = k + 1 < segments.size() ? segments[k + 1].begin : text_size;
    if (offset - seg.source_begin < end - seg.begin) return seg.begin + (offset - seg.source_begin);
  }
  return std::nullopt;
}

Source_expansion::Location Source_expansion::map(uint32_t offset) const {
  return map_source(segments, offset);
}

Source_expansion::Located_range Source_expansion::map(Range range) const {
  return map_source(segments, includes, range);
}

std::optional<Source_path_at> source_path_at(std::string_view t, uint32_t offset) {
  if (offset > t.size()) return std::nullopt;
  size_t line = offset;
  while (line > 0 && t[line - 1] != '\n' && t[line - 1] != '\r') --line;
  size_t p = line;
  while (p < offset && (t[p] == ' ' || t[p] == '\t')) ++p;
  if (t.substr(p, 6) != "SOURCE") return std::nullopt;
  p += 6;
  const size_t after = p;
  while (p < offset && (t[p] == ' ' || t[p] == '\t')) ++p;
  if (p == after || p >= offset || (t[p] != '\'' && t[p] != '"')) return std::nullopt;
  const char quote = t[p];
  const size_t path = p + 1;
  const std::string_view typed = t.substr(path, offset - path);
  if (typed.find(quote) != std::string_view::npos) return std::nullopt;
  Source_path_at out;
  out.path = static_cast<uint32_t>(path);
  const size_t slash = typed.find_last_of('/');
  out.segment = static_cast<uint32_t>(path + (slash == std::string_view::npos ? 0 : slash + 1));
  out.typed = typed;
  return out;
}

std::vector<Source_path_candidate> source_path_candidates(const std::string &base_dir,
                                                          std::string_view typed, size_t max) {
  std::vector<Source_path_candidate> out;
  const size_t slash = typed.find_last_of('/');
  const std::string folder = slash == std::string_view::npos ? "." : std::string(typed.substr(0, slash + 1));
  const std::string last(slash == std::string_view::npos ? typed : typed.substr(slash + 1));
  const std::string dir = resolve_source_path(base_dir, folder);
  if (dir.empty()) return out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end && out.size() < max; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name.starts_with('.') && !last.starts_with('.')) continue;
    std::error_code e2;
    if (it->is_directory(e2)) {
      out.push_back({name, true});
    } else if (it->is_regular_file(e2)) {
      std::string ext = it->path().extension().string();
      for (auto &ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (ext == ".sql") out.push_back({name, false});
    }
  }
  std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
    return a.folder != b.folder ? a.folder : a.name < b.name;
  });
  return out;
}

std::string source_folder(const std::string &document_path) {
  if (document_path.empty()) return {};
  return fs::path(document_path).parent_path().generic_string();
}

std::string source_location(const Source_include &inc, uint32_t offset) {
  const auto slash = inc.path.find_last_of('/');
  return inc.path.substr(slash == std::string::npos ? 0 : slash + 1) + ":" +
         std::to_string(inc.lines.position(inc.text, offset).line + 1);
}

std::string resolve_source_path(const std::string &base_dir, const std::string &file) {
  const fs::path p(file);
  if (p.is_relative() && base_dir.empty()) return {};
  return (fs::path(base_dir) / p).lexically_normal().generic_string();
}

std::vector<Source_problem> source_problems(const std::vector<Source_include> &includes) {
  std::vector<Source_problem> out;
  for (const auto &inc : includes) {
    const auto &d = inc.directive;
    const bool has_slice = d.slice.end > d.slice.begin;
    const Range slice = has_slice ? d.slice : d.statement;
    if (!inc.error.empty()) {
      out.push_back({inc.read ? slice : d.path, true, inc.error});
      continue;
    }
    if (inc.selected.end == inc.selected.begin) {
      out.push_back({slice, false,
                     has_slice ? "the slice selects nothing of " + d.file : d.file + " is empty"});
    }
    for (const auto &n : inc.nested) {
      out.push_back({d.statement, false,
                     d.file + " line " +
                         std::to_string(inc.lines.position(inc.text, n.statement.begin).line + 1) +
                         " has SOURCE '" + n.file +
                         "', which msm does not expand: it expands one level only"});
    }
  }
  return out;
}

Source_expansion expand_sources(std::string_view text, const std::string &base_dir,
                                const Source_reader &read) {
  Source_expansion out;
  auto directives = find_source_directives(text);
  if (directives.empty()) return out;
  out.text.reserve(text.size());
  auto append = [&out](uint32_t source, std::string_view from, uint32_t begin, uint32_t end) {
    if (end <= begin) return;
    out.segments.push_back({static_cast<uint32_t>(out.text.size()), source, begin});
    out.text.append(from.substr(begin, end - begin));
  };
  uint32_t pos = 0;
  for (auto &d : directives) {
    append(0, text, pos, d.line.begin);
    pos = d.line.end;
    Source_include inc;
    inc.path = resolve_source_path(base_dir, d.file);
    if (inc.path.empty()) {
      inc.error = "the path is relative, and the document is not in a folder";
    } else {
      inc.read = read ? read(inc.path, &inc.text) : read_sql_file(inc.path, &inc.text);
      if (!inc.read) {
        inc.text.clear();
        inc.error = "cannot read " + inc.path;
      }
    }
    if (inc.error.empty()) {
      const auto slice = slice_source(inc.text, d.start, d.end);
      inc.error = slice.error;
      inc.selected = slice.range;
      inc.lines = Line_map(inc.text);
    }
    inc.directive = std::move(d);
    out.includes.push_back(std::move(inc));
    Source_include &added = out.includes.back();
    if (!added.error.empty()) continue;
    const auto source = static_cast<uint32_t>(out.includes.size());
    append(source, added.text, added.selected.begin, added.selected.end);
    // A selected part that does not end a line keeps the directive's line
    // break after it, as the script's own (msm's expand_source_directives),
    // so the next line of the script starts its own line again.  A lone
    // "\r" is a line break too, as "\n" to msm, which reads in text mode.
    const Range &line = added.directive.line;
    const auto is_break = [](char c) { return c == '\n' || c == '\r'; };
    if (added.selected.end > added.selected.begin && !is_break(added.text[added.selected.end - 1]) &&
        line.end > line.begin && is_break(text[line.end - 1])) {
      const bool crlf = text[line.end - 1] == '\n' && line.end - 1 > line.begin && text[line.end - 2] == '\r';
      append(0, text, crlf ? line.end - 2 : line.end - 1, line.end);
    }
    const std::string_view selected =
        std::string_view(added.text).substr(added.selected.begin, added.selected.end - added.selected.begin);
    for (auto n : find_source_directives(selected)) {
      for (Range *r : {&n.line, &n.statement, &n.path, &n.slice}) {
        r->begin += added.selected.begin;
        r->end += added.selected.begin;
      }
      added.nested.push_back(std::move(n));
    }
  }
  append(0, text, pos, static_cast<uint32_t>(text.size()));
  return out;
}

}  // namespace mdbls
