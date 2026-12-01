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

#ifndef MDBLS_OUTLINE_H_
#define MDBLS_OUTLINE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mdbls/catalog.h"
#include "mdbls/line_map.h"
#include "mdbls/parser_pool.h"
#include "mdbls/source_include.h"
#include "mdbls/statement_index.h"

namespace mdbls {

// An MSM section banner (msm_plugin's docs/script-format.md, outline
// feature `sections`): offsets in the text of `source`, 0 the script, k
// includes[k - 1].
struct Section {
  std::string id;           // three digits
  std::string title;        // trimmed; may be empty
  uint32_t begin = 0;       // the banner's first character
  uint32_t body_begin = 0;  // the line after the banner's last
  uint32_t source = 0;
};

// Where sections[k] ends: the next banner of its file, else the end of
// that file, `file_size` bytes.
inline uint32_t section_end(const std::vector<Section> &sections, size_t k, size_t file_size) {
  return k + 1 < sections.size() && sections[k + 1].source == sections[k].source
             ? sections[k + 1].begin
             : static_cast<uint32_t>(file_size);
}

struct Outline {
  Catalog catalog;
  size_t ddl_statements = 0;  // statements that may change the catalog
  size_t applied = 0;         // of those, the ones that did
  // DDL that could not be applied, or was applied with a reservation, in
  // the order of the statements (a note from an include where its
  // directive stands)
  std::vector<Note> notes;
  // The section banners of the script, then those of each file it
  // includes (once a file, in the order of includes), each in file order.
  // A duplicate id within one file gets a note (duplicate_section).
  std::vector<Section> sections;
  // The SOURCE directives of a document's outline: an origin with source k
  // points into the text of includes[k - 1].
  std::vector<Source_include> includes;
  // The expanded text it was folded from, with the way back (map()), when
  // there were directives: what references across the includes search.
  struct Expanded {
    std::string text;
    std::vector<Source_expansion::Segment> segments;
    std::shared_ptr<const Statement_index> index;
  };
  std::shared_ptr<const Expanded> expanded;

  Source_expansion::Located_range map(Range range) const {
    return expanded ? map_source(expanded->segments, includes, range)
                    : Source_expansion::Located_range{0, range};
  }
};

struct Outline_options {
  unsigned long version_id = k_default_version_id;
  int priority = 0;
  std::string schema;  // in use before the first statement (build_outline)
};

// Parses the statements of `index` that may change the catalog (CREATE,
// ALTER, DROP, RENAME, USE) on `pool`, then folds them into a Catalog in
// file order.  Everything else, such as a dump's INSERTs, is not parsed.
Outline build_outline(std::string_view text, const Statement_index &index, Parser_pool &pool,
                      const Outline_options &options = {});

// The same, folding into `outline` after what it holds already: one more
// file of a script spread over several.  `source` is what the new origins
// record (Origin::source).
void fold_outline(Outline &outline, std::string_view text, const Statement_index &index,
                  Parser_pool &pool, const Outline_options &options = {}, uint32_t source = 0);

// build_outline for a text with SOURCE directives: `expansion` is
// expand_sources() of it, `index_options` the options its index was built
// with.  The expanded text is indexed and folded, every origin and note is
// mapped back to where it came from, and the includes go to
// Outline::includes.
Outline build_outline(Source_expansion expansion, Parser_pool &pool,
                      const Index_options &index_options, const Outline_options &options = {});

// fold_outline for an expanded text: origins in the including text get
// `source`, those in include k get include_sources[k - 1].  A note on an
// included statement keeps its place in that file (Note::source) and its
// message names the file and line; an include that could not be read gets
// a note at its directive, a directive msm does not expand because it is
// in an included text one where it stands.
void fold_outline(Outline &outline, const Source_expansion &expansion, Parser_pool &pool,
                  const Index_options &index_options, const Outline_options &options,
                  uint32_t source, const std::vector<uint32_t> &include_sources);

// The outline as JSON, format 1; positions are LSP positions (0-based line,
// UTF-16 column).  docs/outline-format.md describes it.
std::string outline_json(const Outline &outline, std::string_view text, const Line_map &lines,
                         std::string_view file = {});

// What this binary's outlines hold beyond format 1 as first published, for
// programs to check (msm's prepare_release): the `outline features:` line of
// `mariadb-lsp --help`, and {"format": 1, "features": [...]}, what
// `mariadb-lsp outline --features` prints.  docs/outline-format.md lists them.
const std::vector<const char *> &outline_features();
std::string outline_features_json();

}  // namespace mdbls

#endif  // MDBLS_OUTLINE_H_
