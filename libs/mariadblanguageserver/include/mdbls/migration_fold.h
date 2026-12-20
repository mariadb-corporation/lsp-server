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

#ifndef MDBLS_MIGRATION_FOLD_H_
#define MDBLS_MIGRATION_FOLD_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mdbls/parser_pool.h"
#include "mdbls/schema_edit.h"
#include "mdbls/statement_index.h"

// Folding a migration (`mariadb-lsp edit --fold`, docs/edit-format.md
// "Folding a migration"): the statements of MSM's pending update, one Save
// of the table editor after another, made into the fewest statements that
// leave the same tables and rows.  An ADD COLUMN takes a later MODIFY of the
// column, an ADD and a DROP of a column or an index go, and the ALTER TABLEs
// of a table merge as merge_alter_statements merges them.
namespace mdbls {

struct Fold_request {
  std::string schema;  // the schema unqualified names belong to; "" for none
  std::vector<std::string> statements;  // in execution order, no delimiter
};

// The request JSON (format 1) read, or why it cannot be (kind bad-request).
std::variant<Fold_request, Edit_error> parse_fold_request(std::string_view json);

struct Folded_statement {
  std::string sql;
  std::vector<size_t> from;  // the inputs it replaces, ascending
  // What it does, as edit tags its migration; an ALTER TABLE of a table
  // only (`tagged`): other statements are passed on untagged.
  bool tagged = false;
  Migration_clause tag;
};

struct Fold_result {
  std::vector<Folded_statement> statements;  // in execution order
  std::vector<size_t> removed;                // inputs that fold to nothing, ascending
};

struct Fold_options {
  std::string sql_mode;
  unsigned long version_id = k_default_version_id;
};

// Folds `request`'s statements.  Every input is in one statement's `from`
// or in `removed`; a statement made of one input is that input's text.
Fold_result fold_migration(const Fold_request &request, Parser_cache &cache, const Fold_options &options = {});

// The grammar symbols the fold looks for that the grammar does not have;
// empty unless the grammar changed.
std::vector<std::string> fold_missing_grammar_symbols();

// {"format": 1, "statements": [...], "removed": [...]}.
std::string fold_result_json(const Fold_result &result);
// {"error": {"kind": ..., "message": ...}}: edit's error without `edit`.
std::string fold_error_json(const Edit_error &error);

}  // namespace mdbls

#endif  // MDBLS_MIGRATION_FOLD_H_
