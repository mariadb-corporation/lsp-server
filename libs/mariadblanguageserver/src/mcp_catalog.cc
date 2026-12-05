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

#include "mdbls/mcp_catalog.h"

#include <chrono>
#include <iterator>
#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "catalog_builder.h"
#include "mdbls/lsp/server.h"
#include "text_util.h"

namespace mdbls {

namespace {

using Json = rapidjson::Value;

// The member, or nullptr when missing or null.
const Json *member(const Json &o, const char *key) {
  if (!o.IsObject()) return nullptr;
  const auto it = o.FindMember(key);
  return it == o.MemberEnd() || it->value.IsNull() ? nullptr : &it->value;
}

// A member as text: strings as they are, numbers and booleans spelled out,
// "" when missing.  The tools report flags as 0/1 and some values as
// either, depending on the server.
std::string text(const Json &o, const char *key) {
  const Json *v = member(o, key);
  if (v == nullptr) return {};
  if (v->IsString()) return std::string(v->GetString(), v->GetStringLength());
  if (v->IsBool()) return v->GetBool() ? "1" : "0";
  if (v->IsInt64()) return std::to_string(v->GetInt64());
  if (v->IsUint64()) return std::to_string(v->GetUint64());
  if (v->IsDouble()) return std::to_string(v->GetDouble());
  return {};
}

std::optional<std::string> optional_text(const Json &o, const char *key) {
  return member(o, key) == nullptr ? std::nullopt : std::optional<std::string>(text(o, key));
}

// A non-empty member as text.
std::optional<std::string> nonempty(const Json &o, const char *key) {
  auto t = optional_text(o, key);
  return t && !t->empty() ? t : std::nullopt;
}

bool flag(const Json &o, const char *key) {
  const Json *v = member(o, key);
  if (v == nullptr) return false;
  if (v->IsBool()) return v->GetBool();
  if (v->IsNumber()) return v->GetDouble() != 0;
  if (v->IsString()) {
    const std::string_view s(v->GetString(), v->GetStringLength());
    return s == "1" || iequals(s, "true");
  }
  return false;
}

// A JSON object of string arguments.
std::string arguments(std::initializer_list<std::pair<const char *, std::string_view>> args) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  for (const auto &[key, value] : args) {
    w.Key(key);
    w.String(value.data(), static_cast<rapidjson::SizeType>(value.size()));
  }
  w.EndObject();
  return std::string(buf.GetString(), buf.GetSize());
}

// db.get_schema_columns' arguments: the objects named.
std::string schema_columns_arguments(const std::string &schema, const std::vector<std::string> &names) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  w.Key("schema_name");
  w.String(schema.c_str(), static_cast<rapidjson::SizeType>(schema.size()));
  w.Key("object_names");
  w.StartArray();
  for (const auto &n : names) w.String(n.c_str(), static_cast<rapidjson::SizeType>(n.size()));
  w.EndArray();
  w.EndObject();
  return std::string(buf.GetString(), buf.GetSize());
}

// The arguments of a listing: db.list_schemas (`schema` null) or
// db.list_objects of `type`, a page of k_list_page and one more (which
// tells whether there are more), the names starting with `prefix`.
std::string listing_arguments(const std::string *schema, std::string_view type, const std::string &prefix) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  w.StartObject();
  if (schema != nullptr) {
    w.Key("schema_name");
    w.String(schema->c_str(), static_cast<rapidjson::SizeType>(schema->size()));
    w.Key("object_type");
    w.String(type.data(), static_cast<rapidjson::SizeType>(type.size()));
  }
  w.Key("limit");
  w.Uint64(k_list_page + 1);
  if (!prefix.empty()) {
    w.Key("name_prefix");
    w.String(prefix.c_str(), static_cast<rapidjson::SizeType>(prefix.size()));
  }
  w.EndObject();
  return std::string(buf.GetString(), buf.GetSize());
}

// An array of strings as a list; empty when it is not one.
std::vector<std::string> strings(const Json &o, const char *key) {
  std::vector<std::string> out;
  const Json *a = member(o, key);
  if (a == nullptr || !a->IsArray()) return out;
  for (const auto &v : a->GetArray()) out.push_back(v.IsString() ? std::string(v.GetString(), v.GetStringLength()) : "");
  return out;
}

const char *const k_server_sql =
    "SELECT @@sql_mode AS sql_mode, VERSION() AS version, DATABASE() AS schema_name";

// The first row of db.execute_sql's result: result_sets[0].rows[0], or
// rows[0] as older shells report it.
const Json *first_row(const Json &result) {
  const Json *sets = member(result, "result_sets");
  const Json *rows = sets != nullptr && sets->IsArray() && !sets->Empty()
                         ? member((*sets)[0], "rows")
                         : member(result, "rows");
  return rows != nullptr && rows->IsArray() && !rows->Empty() ? &(*rows)[0] : nullptr;
}

void read_schema_object(const Json &o, const std::string &schema, Catalog_details &out);

// The tool calls of one reading, and the first failure.
struct Reading {
  const Tool_caller &call;
  const Mcp_catalog_options &options;
  std::string error;
  bool permanent = false;

  // Calls `tool`; false, with `error` set, when it failed or the reading
  // was cancelled.
  bool run(std::string_view tool, const std::string &args, rapidjson::Document *out) {
    if (options.cancelled && options.cancelled()) {
      error = "cancelled";
      return false;
    }
    if (const auto f = call(tool, args, out)) {
      error = std::string(tool) + ": " + f->message;
      permanent = f->permanent;
      return false;
    }
    return true;
  }

  // A listing call's rows into `out` (at most k_list_page); false when
  // the answer is not a list.
  bool rows(std::string_view tool, const rapidjson::Document &d, Listed_names &out, bool objects,
            const char *type) {
    if (!d.IsArray()) {
      error = std::string(tool) + ": not a list";
      return false;
    }
    out.complete = d.Size() <= k_list_page;
    for (const auto &r : d.GetArray()) {
      if (out.names.size() == k_list_page) break;
      Listed_names::Name n;
      n.name = text(r, objects ? "name" : "schema_name");
      if (n.name.empty()) continue;
      n.type = type != nullptr ? type : objects ? text(r, "type") : "schema";
      if (const auto comment = nonempty(r, objects ? "comment" : "schema_comment")) n.comment = *comment;
      out.names.push_back(std::move(n));
    }
    return true;
  }

  // A page of the server's schemas starting with `prefix`.
  bool list_schemas(const std::string &prefix, Listed_names &out) {
    rapidjson::Document d;
    out = {"", "schema", prefix, false, {}};
    return run("db.list_schemas", listing_arguments(nullptr, {}, prefix), &d) &&
           rows("db.list_schemas", d, out, false, nullptr);
  }

  // A page of the objects of `type` of `schema` starting with `prefix`.
  bool list_objects(const std::string &schema, const char *type, const std::string &prefix,
                    Listed_names &out) {
    rapidjson::Document d;
    out = {schema, type, prefix, false, {}};
    return run("db.list_objects", listing_arguments(&schema, type, prefix), &d) &&
           rows("db.list_objects", d, out, true, type);
  }

  // The objects of `types` in `schema` starting with `prefix`: one call for
  // every type (object_type "all") where the tool has it, else one per
  // type.  Into `out`.
  bool list_objects(const std::string &schema, const std::set<std::string> &types,
                    const std::string &prefix, std::vector<Listed_names> &out) {
    bool all_types = options.state == nullptr || !options.state->no_all_types;
    const auto no_all_types = [&] {
      all_types = false;
      if (options.state != nullptr) options.state->no_all_types = true;
    };
    std::set<std::string> left = types;
    if (all_types) {
      rapidjson::Document d;
      if (run("db.list_objects", listing_arguments(&schema, "all", prefix), &d)) {
        Listed_names got{schema, "", prefix, false, {}};
        // A tool that does not know "all" may list tables without types.
        const bool typed = d.IsArray() && std::all_of(d.Begin(), d.End(), [](const Json &r) {
                             return member(r, "type") != nullptr;
                           });
        if (typed && rows("db.list_objects", d, got, true, nullptr)) {
          out.push_back(std::move(got));
          return true;
        }
        no_all_types();
      } else if (!permanent) {
        return false;
      } else {
        // Refused for good: no "all" here, unless the schema is what the
        // tool refuses, which a call for one type tells.
        const std::string refused = error;
        Listed_names first;
        if (!list_objects(schema, left.begin()->c_str(), prefix, first)) {
          // Refused too: the schema is what the tool refuses.  A failure
          // that may pass says nothing either way and stands as it is.
          if (permanent) error = refused;
          return false;
        }
        no_all_types();
        left.erase(left.begin());
        out.push_back(std::move(first));
      }
      error.clear();
      permanent = false;
    }
    for (const auto &type : left) {
      Listed_names got;
      if (!list_objects(schema, type.c_str(), prefix, got)) return false;
      out.push_back(std::move(got));
    }
    return true;
  }

  bool details(const std::string &schema, const std::string &name, const char *type,
               rapidjson::Document *out) {
    return run("db.get_object_details",
               arguments({{"schema_name", schema}, {"object_name", name}, {"object_type", type}}),
               out);
  }

  // One db.get_schema_columns call for the tables and views `names`, into
  // `out`.
  bool schema_columns(const std::string &schema, const std::vector<std::string> &names, Catalog_details &out) {
    rapidjson::Document d;
    if (!run("db.get_schema_columns", schema_columns_arguments(schema, names), &d)) return false;
    const Json *objects = member(d, "objects");
    if (objects == nullptr || !objects->IsArray()) {
      error = "db.get_schema_columns: no list of objects";
      return false;
    }
    for (const auto &o : objects->GetArray()) read_schema_object(o, schema, out);
    return true;
  }

  // The tables and views of `keys`, all of one schema, by name through
  // db.get_schema_columns, k_schema_columns_page a call.
  bool schema_objects(const std::string &schema, const std::vector<Object_key> &keys, Catalog_details &out) {
    // Tables and views share their names: no name twice.
    std::vector<std::string> names;
    for (const auto &k : keys) {
      if (std::none_of(names.begin(), names.end(), [&](const std::string &n) { return iequals(n, k.name); })) {
        names.push_back(k.name);
      }
    }
    for (size_t i = 0; i < names.size(); i += k_schema_columns_page) {
      const std::vector<std::string> page(names.begin() + static_cast<std::ptrdiff_t>(i),
                                          names.begin() + static_cast<std::ptrdiff_t>(
                                                              std::min(names.size(), i + k_schema_columns_page)));
      if (!schema_columns(schema, page, out)) return false;
    }
    return true;
  }
};

void read_columns(const Json &details, Table *table, View *view) {
  const Json *columns = member(details, "columns");
  if (columns == nullptr || !columns->IsArray()) return;
  for (const auto &c : columns->GetArray()) {
    if (view != nullptr) {
      view->columns.push_back(text(c, "name"));
      continue;
    }
    Column col;
    col.name = text(c, "name");
    col.type = collapse(text(c, "datatype"));
    col.nullable = !flag(c, "not_null");
    col.default_value = optional_text(c, "column_default");
    col.auto_increment = text(c, "id_generation") == "auto_inc";
    col.comment = nonempty(c, "comment");
    col.collation = nonempty(c, "collation");
    table->columns.push_back(std::move(col));
  }
}

// "primary" or "unique" for a key's type as the tools report it ("PRIMARY
// KEY", "UNIQUE"), "" for others.
std::string key_kind(const Json &o, const char *key) {
  const std::string type = upper(text(o, key));
  return type == "PRIMARY KEY" ? "primary" : type == "UNIQUE" ? "unique" : "";
}

// The primary key and the unique keys: one row per constrained column,
// in constraint order.  Foreign keys come from the references.
void read_constraints(const Json &details, Table &t) {
  const Json *rows = member(details, "constraints");
  if (rows == nullptr || !rows->IsArray()) return;
  for (const auto &r : rows->GetArray()) {
    const std::string kind = key_kind(r, "constraint_type");
    if (kind.empty()) continue;
    const std::string name = text(r, "constraint_name");
    if (t.indexes.empty() || t.indexes.back().name != name || t.indexes.back().kind != kind) {
      Index ix;
      ix.name = name;
      ix.kind = kind;
      t.indexes.push_back(std::move(ix));
    }
    if (const auto column = nonempty(r, "column_name")) t.indexes.back().key_parts.emplace_back().column = *column;
  }
}

// The foreign keys of the table itself (the n:1 references) into `t`, and
// those of other tables that point at it (1:1 and 1:n) into `incoming`.
void read_references(const Json &details, const std::string &schema, Table &t,
                     Catalog_details *incoming) {
  const Json *rows = member(details, "references");
  if (rows == nullptr || !rows->IsArray()) return;
  for (const auto &r : rows->GetArray()) {
    const Json *mapping = member(r, "reference_mapping");
    rapidjson::Document parsed;
    if (mapping != nullptr && mapping->IsString()) {
      // Not expanded by the tool: as the server assembled it.
      parsed.Parse(mapping->GetString(), mapping->GetStringLength());
      if (parsed.HasParseError()) continue;
      mapping = &parsed;
    }
    if (mapping == nullptr) continue;
    const std::string kind = text(*mapping, "kind");
    Foreign_key fk;
    const std::string constraint = text(*mapping, "constraint");
    fk.name = constraint.substr(constraint.find('.') == std::string::npos ? 0 : constraint.find('.') + 1);
    const Json *pairs = member(*mapping, "column_mapping");
    if (kind == "n:1") {
      fk.ref_schema = text(*mapping, "referenced_schema");
      fk.ref_table = text(*mapping, "referenced_table");
      if (pairs != nullptr && pairs->IsArray()) {
        for (const auto &pair : pairs->GetArray()) {
          fk.columns.push_back(text(pair, "base"));
          fk.ref_columns.push_back(text(pair, "ref"));
        }
      }
      t.foreign_keys.push_back(std::move(fk));
    } else if (incoming != nullptr) {
      // "referenced" is the other table here, and "base" this one's column.
      fk.ref_schema = schema;
      fk.ref_table = t.name;
      if (pairs != nullptr && pairs->IsArray()) {
        for (const auto &pair : pairs->GetArray()) {
          fk.columns.push_back(text(pair, "ref"));
          fk.ref_columns.push_back(text(pair, "base"));
        }
      }
      incoming->incoming.emplace_back(text(*mapping, "referenced_schema"),
                                      text(*mapping, "referenced_table"), std::move(fk));
    }
  }
}

void read_routine(const Json &details, Routine &rt) {
  if (const Json *params = member(details, "parameters"); params != nullptr && params->IsArray()) {
    for (const auto &p : params->GetArray()) {
      Parameter prm;
      prm.mode = upper(text(p, "mode"));
      prm.name = text(p, "name");
      prm.type = collapse(text(p, "datatype"));
      rt.parameters.push_back(std::move(prm));
    }
  }
  rt.returns = collapse(text(details, "returns"));
}

// One object of db.get_schema_columns: a table with its columns, keys and
// own foreign keys, or a view with its columns.
void read_schema_object(const Json &o, const std::string &schema, Catalog_details &out) {
  if (text(o, "type") == "view") {
    View v;
    v.name = text(o, "name");
    read_columns(o, nullptr, &v);
    out.views.emplace_back(schema, std::move(v));
    return;
  }
  Table t;
  t.name = text(o, "name");
  if (const auto comment = nonempty(o, "comment")) t.options.emplace_back("comment", *comment);
  read_columns(o, &t, nullptr);
  if (const Json *keys = member(o, "keys"); keys != nullptr && keys->IsArray()) {
    for (const auto &k : keys->GetArray()) {
      const std::string kind = key_kind(k, "type");
      if (kind.empty()) continue;
      Index ix;
      ix.name = text(k, "name");
      ix.kind = kind;
      for (auto &column : strings(k, "columns")) ix.key_parts.emplace_back().column = std::move(column);
      t.indexes.push_back(std::move(ix));
    }
  }
  if (const Json *fks = member(o, "foreign_keys"); fks != nullptr && fks->IsArray()) {
    for (const auto &k : fks->GetArray()) {
      Foreign_key fk;
      fk.name = text(k, "name");
      fk.columns = strings(k, "columns");
      fk.ref_schema = text(k, "referenced_schema");
      fk.ref_table = text(k, "referenced_table");
      fk.ref_columns = strings(k, "referenced_columns");
      t.foreign_keys.push_back(std::move(fk));
    }
  }
  out.tables.emplace_back(schema, std::move(t));
}

}  // namespace

std::optional<Live_snapshot> fetch_mcp_catalog(const Tool_caller &call, std::string *error,
                                               bool *permanent,
                                               const Mcp_catalog_options &options) {
  Reading reading{call, options, {}, false};
  auto fail = [&]() -> std::optional<Live_snapshot> {
    if (error != nullptr) *error = reading.error;
    if (permanent != nullptr) *permanent = reading.permanent;
    return std::nullopt;
  };
  rapidjson::Document d;
  Live_snapshot snap;
  if (!reading.run("db.execute_sql", arguments({{"sql", k_server_sql}}), &d)) return fail();
  if (const Json *row = first_row(d)) {
    snap.server.sql_mode = text(*row, "sql_mode");
    snap.server.version = text(*row, "version");
    snap.server.current_schema = text(*row, "schema_name");
  }
  snap.server.version_id = lsp::parse_server_version(snap.server.version);

  Listed_names schemas;
  if (!reading.list_schemas("", schemas)) return fail();
  std::vector<Schema> out;
  for (const auto &n : schemas.names) {
    Schema &sc = out.emplace_back();
    sc.name = n.name;
    sc.declared = true;
    // Its objects are listed when a request needs them.
    sc.listing.partial = true;
    if (!n.comment.empty()) sc.options.emplace_back("comment", n.comment);
  }
  Listing listing;
  listing.partial = !schemas.complete;
  snap.catalog = std::make_shared<const Catalog>(Catalog::from_schemas(std::move(out), std::move(listing)));
  snap.fetched = std::chrono::system_clock::now();
  if (options.state != nullptr) *options.state = {};
  return snap;
}

std::optional<Catalog_details> fetch_mcp_details(const Tool_caller &call,
                                                const std::vector<Object_key> &objects,
                                                std::string *error, bool *permanent,
                                                const Mcp_catalog_options &options) {
  Reading reading{call, options, {}, false};
  Catalog_details out;
  auto fail = [&]() -> std::optional<Catalog_details> {
    if (error != nullptr) *error = reading.error;
    if (permanent != nullptr) *permanent = reading.permanent;
    return std::nullopt;
  };
  bool no_schema_columns = options.state != nullptr && options.state->no_schema_columns;

  // Listings first: the server's schemas, then the objects of a schema by
  // name prefix, all the types asked for in one go.
  std::map<std::pair<std::string, std::string>, std::set<std::string>> listings;
  std::vector<Object_key> wanted;
  for (const auto &o : objects) {
    if (!is_listing(o)) {
      wanted.push_back(o);
    } else if (listed_type(o) == "schema") {
      Listed_names got;
      if (!reading.list_schemas(o.name, got)) return fail();
      out.listed.push_back(std::move(got));
    } else {
      listings[{o.schema, o.name}].insert(std::string(listed_type(o)));
    }
  }
  // A schema the catalog does not know may not be there: refused for good,
  // it has nothing to list or describe, and the rest is read all the same.
  const auto unknown_schema = [&](const std::string &schema) {
    return options.catalog == nullptr || options.catalog->find(schema) == nullptr;
  };
  const auto nothing_there = [&](const std::string &schema) {
    if (!reading.permanent || !unknown_schema(schema)) return false;
    reading.error.clear();
    reading.permanent = false;
    return true;
  };
  for (const auto &[at, types] : listings) {
    if (!reading.list_objects(at.first, types, at.second, out.listed) && !nothing_there(at.first)) {
      return fail();
    }
  }

  // Tables and views by schema, a call per k_schema_columns_page; the rest
  // one call each.
  std::map<std::string, std::vector<Object_key>> by_schema;
  std::vector<Object_key> singles;
  for (const auto &o : wanted) {
    if (!no_schema_columns && (o.type == "table" || o.type == "view")) {
      by_schema[o.schema].push_back(o);
    } else {
      singles.push_back(o);
    }
  }
  for (auto &[schema, keys] : by_schema) {
    if (!no_schema_columns) {
      Catalog_details got;
      if (reading.schema_objects(schema, keys, got)) {
        std::move(got.tables.begin(), got.tables.end(), std::back_inserter(out.tables));
        std::move(got.views.begin(), got.views.end(), std::back_inserter(out.views));
        continue;
      }
      if (nothing_there(schema)) continue;
      // Only db.get_schema_columns was called: failing for good, it is not there.
      if (!reading.permanent) return fail();
      // No such tool here: one call per object from now on.
      no_schema_columns = true;
      if (options.state != nullptr) options.state->no_schema_columns = true;
      reading.error.clear();
      reading.permanent = false;
    }
    singles.insert(singles.end(), keys.begin(), keys.end());
  }

  // Without db.get_schema_columns, a table or view the catalog does not
  // list is looked for by name first: db.get_object_details fails on one
  // that is not there.
  if (no_schema_columns) {
    std::vector<Object_key> found;
    for (const auto &o : singles) {
      const Schema *sc = options.catalog != nullptr ? options.catalog->find(o.schema) : nullptr;
      const bool known = sc != nullptr && (o.type == "table"   ? sc->table(o.name) != nullptr
                                           : o.type == "view" ? sc->view(o.name) != nullptr
                                                              : sc->routine(o.name, o.type) != nullptr);
      if (known || (o.type != "table" && o.type != "view")) {
        found.push_back(o);
        continue;
      }
      for (const char *type : {"table", "view"}) {
        Listed_names got;
        if (!reading.list_objects(o.schema, type, o.name, got)) return fail();
        for (const auto &n : got.names) {
          if (iequals(n.name, o.name)) found.push_back({o.schema, n.name, type});
        }
        out.listed.push_back(std::move(got));
      }
    }
    singles = std::move(found);
  }

  rapidjson::Document d;
  for (const auto &o : singles) {
    if (!reading.details(o.schema, o.name, o.type.c_str(), &d)) return fail();
    if (o.type == "table") {
      Table t;
      t.name = o.name;
      if (const Json *basic = member(d, "basic")) {
        if (const auto comment = nonempty(*basic, "comment")) t.options.emplace_back("comment", *comment);
      }
      read_columns(d, &t, nullptr);
      read_constraints(d, t);
      read_references(d, o.schema, t, &out);
      out.tables.emplace_back(o.schema, std::move(t));
    } else if (o.type == "view") {
      View v;
      v.name = o.name;
      read_columns(d, nullptr, &v);
      out.views.emplace_back(o.schema, std::move(v));
    } else {
      Routine rt;
      rt.name = o.name;
      rt.kind = o.type;
      read_routine(d, rt);
      out.routines.emplace_back(o.schema, std::move(rt));
    }
  }
  return out;
}

}  // namespace mdbls
