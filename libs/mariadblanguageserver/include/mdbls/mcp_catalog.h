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

#ifndef MDBLS_MCP_CATALOG_H_
#define MDBLS_MCP_CATALOG_H_

// A server's catalog read through MariaDB Shell's MCP server (its db.*
// tools) rather than a direct connection: what `mariadb-lsp lsp --mcp`
// does, the tool calls made by its client, which has the MCP server.

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <rapidjson/document.h>

#include "mdbls/live_catalog.h"

namespace mdbls {

// Why a tool call failed.
struct Tool_failure {
  std::string message;
  bool permanent = false;  // another call would fail the same way
};

// Calls one tool of the MCP server on the connection the catalog is read
// for: `arguments_json` is the tool's arguments as a JSON object, and the
// tool's result is parsed into `result`.  nullopt on success.
using Tool_caller = std::function<std::optional<Tool_failure>(
    std::string_view tool, const std::string &arguments_json, rapidjson::Document *result)>;

// What the calls of one connection learn for those after them.  Used on
// the live catalog's thread only.
struct Mcp_connection_state {
  // A db.get_schema_columns call failed for good: an MCP server or client
  // without the tool.  Tables and views are then read one
  // db.get_object_details call each.  Cleared by the next reading.
  bool no_schema_columns = false;
  // db.list_objects does not take object_type "all" (refused, or rows
  // without a type): listings take a call per type.  Cleared by the next
  // reading.
  bool no_all_types = false;
};

struct Mcp_catalog_options {
  // Asked between tool calls: true gives up the reading.
  std::function<bool()> cancelled;
  // Kept across the readings and detail calls of one connection; may be
  // null.
  Mcp_connection_state *state = nullptr;
  // fetch_mcp_details: the catalog the objects are wanted for; null when
  // there is none yet.
  const Catalog *catalog = nullptr;
};

// The most tables and views one db.get_schema_columns call describes.
constexpr size_t k_schema_columns_page = 100;
// The most names one listing (db.list_schemas, db.list_objects) reads; it
// asks for one more, which tells whether there are more.
constexpr size_t k_list_page = 1000;

// Reads the server's sql_mode, version and current schema (db.execute_sql)
// and the names of its schemas, a page of k_list_page (db.list_schemas):
// two calls.  No schema's objects are listed (Schema::listing is partial
// with no parts); more than a page of schemas leaves the schema listing
// partial too.  What a request needs is read later (fetch_mcp_details).
// nullopt, with `error` and `permanent` set, on the first call that fails.
// Clears `options.state` when it succeeds.
std::optional<Live_snapshot> fetch_mcp_catalog(const Tool_caller &call, std::string *error,
                                               bool *permanent,
                                               const Mcp_catalog_options &options = {});

// What a request wants (see Object_key):
//
// Listings (listing_key): of schemas, a page of db.list_schemas by
// name_prefix; of a schema's objects, a page of db.list_objects by
// name_prefix for all the types wanted at that prefix in one call
// (object_type "all"), or, where the tool lacks that (noted in
// `options.state`), one call per type.
//
// Details: a table's columns, primary and unique keys and its own foreign
// keys; a view's columns; a routine's parameters and return type.  Tables
// and views come from db.get_schema_columns by name, per schema, at most
// k_schema_columns_page a call, also those the catalog does not list (a
// name not there is just not described).  Without the tool (a call fails
// for good; noted in `options.state`), and for routines, one
// db.get_object_details call each, which also lists the foreign keys of
// other tables that point at a table (Catalog_details::incoming); a table
// or view `options.catalog` does not list is then looked for by name
// prefix first.
std::optional<Catalog_details> fetch_mcp_details(const Tool_caller &call,
                                                const std::vector<Object_key> &objects,
                                                std::string *error, bool *permanent,
                                                const Mcp_catalog_options &options = {});

}  // namespace mdbls

#endif  // MDBLS_MCP_CATALOG_H_
