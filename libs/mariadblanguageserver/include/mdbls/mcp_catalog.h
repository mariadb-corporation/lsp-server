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
#include <map>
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

// What the readings of one connection learn for the calls after them.
// Used on the live catalog's thread only.
struct Mcp_connection_state {
  // A db.get_schema_columns call failed for good: an MCP server or client
  // without the tool.  Tables and views are then read one
  // db.get_object_details call each.  Asked again after the next reading.
  bool no_schema_columns = false;
  // The number of tables and views of each schema, as the last reading
  // listed them.
  std::map<std::string, size_t> objects;
};

struct Mcp_catalog_options {
  // Asked between tool calls: true gives up the reading.
  std::function<bool()> cancelled;
  // Kept across the readings and detail calls of one connection; may be
  // null, which reads the tables and views asked for by name.
  Mcp_connection_state *state = nullptr;
};

// The most tables and views one db.get_schema_columns call describes: a
// schema with no more is read whole when one of them is needed; a bigger
// one by name, at most this many at a time, the rest in the background.
constexpr size_t k_schema_columns_page = 100;

// Reads the server's sql_mode, version and current schema (db.execute_sql),
// its schemas (db.list_schemas), each schema's tables and views
// (db.list_objects), and, for the user schemas, the names of their
// routines, triggers, events and sequences.  The tables, views and routines
// of the user schemas are stubs (Table::stub): their details take a call
// each, made when a request first needs them (fetch_mcp_details).  System
// schemas list their tables and views by name only.  performance_schema is
// left out, as the direct reader leaves it out.  nullopt, with `error` and
// `permanent` set, on the first call that fails.  Resets `options.state`.
std::optional<Live_snapshot> fetch_mcp_catalog(const Tool_caller &call, std::string *error,
                                               bool *permanent,
                                               const Mcp_catalog_options &options = {});

// The details of stubs: a table's columns, primary and unique keys and its
// own foreign keys; a view's columns; a routine's parameters and return
// type.
//
// Tables and views come from db.get_schema_columns, per schema: the whole
// schema, in pages of k_schema_columns_page, when the last reading listed
// no more objects in it than that; otherwise those asked for by name, with
// the schema named in Catalog_details::fill so the rest is read in the
// background.  Without the tool (a call fails for good; noted in
// `options.state`), and for routines, one db.get_object_details call each,
// which also lists the foreign keys of other tables that point at a table
// (Catalog_details::incoming).
std::optional<Catalog_details> fetch_mcp_details(const Tool_caller &call,
                                                const std::vector<Object_key> &objects,
                                                std::string *error, bool *permanent,
                                                const Mcp_catalog_options &options = {});

}  // namespace mdbls

#endif  // MDBLS_MCP_CATALOG_H_
