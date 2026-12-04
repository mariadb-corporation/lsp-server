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

#ifndef MDBLS_CANONICAL_H_
#define MDBLS_CANONICAL_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mdbls/parser_pool.h"

// Canonical keys of queries and expressions (`mariadb-lsp canonical`,
// docs/canonical-format.md): a text that comes out the same for what was
// written and for the server's own rewrite of it (SHOW CREATE VIEW / TABLE),
// and different when the meaning differs.  Where the key cannot be sure,
// there is none, with a reason: a wrong "equal" is worse than no answer.
namespace mdbls {

// The version of the key format and of the request and answer.
constexpr int k_canonical_format = 1;

struct Canonical_column {
  std::string name;
  std::string column_type;  // as the outline gives it; "" when not known
};

struct Canonical_table {
  std::string name;
  std::vector<Canonical_column> columns;
};

// A view a query may read: its column list, else its definition's output
// names.
struct Canonical_view {
  std::string name;
  std::vector<std::string> columns;
  std::string definition;
};

struct Canonical_catalog {
  std::string database;  // the schema the objects live in
  std::vector<Canonical_table> tables;
  std::vector<Canonical_view> views;
  std::vector<std::string> functions;  // stored functions
  // The connection's character set when the objects were created: what
  // CAST(x AS CHAR) without a character set converts to.
  std::string charset = "utf8mb4";
};

enum class Canonical_kind : uint8_t { query, expression, partitioning };

// The item kinds this binary keys, as the `canonical kinds:` line of --help
// lists them, separated by blanks.
constexpr const char *k_canonical_kinds = "query expression partitioning";

struct Canonical_item {
  std::string id;
  Canonical_kind kind = Canonical_kind::query;
  std::string text;
  // query: the view's column list, if it has one.
  std::optional<std::vector<std::string>> columns;
  // expression, partitioning: the table whose columns it names; expression:
  // the column whose DEFAULT or ON UPDATE it is, if it is one.
  std::string table;
  std::string column;
};

struct Canonical_result {
  std::string id;
  std::optional<std::string> key;
  // Without a key: unknown-function, unknown-table, unresolved-column,
  // ambiguous-column, unsupported, syntax-error.
  std::string reason;
  std::string detail;  // what the reason is about, for a person
};

struct Canonical_options {
  std::string sql_mode;
  unsigned long version_id = 130100;
};

Canonical_result canonical_key(const Canonical_catalog &catalog, const Canonical_item &item,
                               Parser_cache &cache, const Canonical_options &options = {});

struct Canonical_request {
  Canonical_catalog catalog;
  std::vector<Canonical_item> items;
};

// Reads a request (docs/canonical-format.md); false with `error` set when it
// is not one.
bool parse_canonical_request(std::string_view json, Canonical_request *out, std::string *error);

std::string canonical_json(const std::vector<Canonical_result> &results);

}  // namespace mdbls

#endif  // MDBLS_CANONICAL_H_
