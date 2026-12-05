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

// The catalog read through MariaDB Shell's MCP server: the db.* tool
// results, as the MCP plugin shapes them, mapped onto the catalog model.

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "mdbls/mcp_catalog.h"

using mdbls::fetch_mcp_catalog;
using mdbls::Mcp_catalog_options;
using mdbls::Tool_caller;
using mdbls::Tool_failure;

namespace {

using mdbls::listing_key;
using mdbls::Object_key;

// The item and sale tables as db.get_schema_columns describes them.
const char *const k_item_object =
    R"json({"name":"item","type":"table","comment":"for sale",
          "columns":[
            {"name":"id","datatype":"int(11)","not_null":1,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":"auto_inc","comment":"","column_default":null,"charset":null,"collation":null},
            {"name":"label","datatype":"varchar(40)","not_null":1,"is_primary":0,"is_unique":1,"is_generated":0,"id_generation":null,"comment":"shown to buyers","column_default":"'none'","charset":"utf8mb4","collation":"utf8mb4_uca1400_ai_ci"},
            {"name":"price","datatype":"decimal(10,2)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null,"charset":null,"collation":null}],
          "keys":[{"name":"PRIMARY","type":"PRIMARY KEY","columns":["id"]},{"name":"label","type":"UNIQUE","columns":["label"]}],
          "foreign_keys":[]})json";
const char *const k_sale_object =
    R"json({"name":"sale","type":"table","comment":"",
          "columns":[
            {"name":"id","datatype":"int(11)","not_null":true,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
            {"name":"item_id","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
            {"name":"qty","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":"1"}],
          "keys":[{"name":"PRIMARY","type":"PRIMARY KEY","columns":["id"]}],
          "foreign_keys":[{"name":"sale_ibfk_1","columns":["item_id"],"referenced_schema":"store","referenced_table":"item","referenced_columns":["id"]}]})json";

std::string schema_columns(std::initializer_list<const char *> objects) {
  std::string out = R"json({"schema":"store","objects":[)json";
  const char *sep = "";
  for (const char *o : objects) {
    out += sep;
    out += o;
    sep = ",";
  }
  return out + "]}";
}

// The answers of a server with one user schema and two system schemas, by
// tool and the arguments that matter.
const std::map<std::string, std::string> k_answers = {
    {"db.execute_sql",
     R"json({"result_sets":[{"columns":["sql_mode","version","schema_name"],"rows":[{"sql_mode":"ANSI_QUOTES,STRICT_TRANS_TABLES","version":"11.8.3-MariaDB","schema_name":"store"}]}]})json"},
    {"db.list_schemas limit=1001",
     R"json([{"schema_name":"information_schema","schema_type":"System Information Schema","schema_comment":""},
         {"schema_name":"performance_schema","schema_type":"User Schema","schema_comment":""},
         {"schema_name":"store","schema_type":"User Schema","schema_comment":"the shop"}])json"},
    {"db.list_objects store all limit=1001",
     R"json([{"name":"cheap","type":"view","comment":"VIEW"},{"name":"item","type":"table","comment":"for sale"},
         {"name":"item_seq","type":"sequence","datatype":"bigint(20)"},{"name":"nightly","type":"event"},
         {"name":"price_of","type":"function"},{"name":"restock","type":"procedure"},
         {"name":"sale","type":"table","comment":""},{"name":"sale_bi","type":"trigger"}])json"},
    {"db.list_objects store table limit=1001", R"json([{"name":"item","comment":"for sale"},{"name":"sale","comment":""}])json"},
    {"db.list_objects store view limit=1001", R"json([{"name":"cheap","comment":"VIEW"}])json"},
    {"db.list_objects store procedure limit=1001", R"json([{"name":"restock"}])json"},
    {"db.list_objects store function limit=1001", R"json([{"name":"price_of"}])json"},
    {"db.list_objects store all limit=1001 prefix=it",
     R"json([{"name":"item","type":"table","comment":"for sale"},{"name":"item_seq","type":"sequence"}])json"},
    {"db.get_object_details store item table",
     R"json({"basic":{"schema":"store","name":"item","type":"table","comment":"for sale"},
         "columns":[
           {"name":"id","datatype":"int(11)","not_null":1,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":"auto_inc","comment":"","column_default":null,"charset":null,"collation":null},
           {"name":"label","datatype":"varchar(40)","not_null":1,"is_primary":0,"is_unique":1,"is_generated":0,"id_generation":null,"comment":"shown to buyers","column_default":"'none'","charset":"utf8mb4","collation":"utf8mb4_uca1400_ai_ci"},
           {"name":"price","datatype":"decimal(10,2)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null,"charset":null,"collation":null}],
         "constraints":[
           {"constraint_name":"PRIMARY","constraint_type":"PRIMARY KEY","column_name":"id"},
           {"constraint_name":"label","constraint_type":"UNIQUE","column_name":"label"}],
         "references":[
           {"position":1001,"name":"sale","ref_column_names":"item_id",
            "reference_mapping":{"kind":"1:n","constraint":"store.sale_ibfk_1","to_many":true,"referenced_schema":"store","referenced_table":"sale","column_mapping":[{"base":"id","ref":"item_id"}]},
            "table_schema":"store","table_name":"item"}]})json"},
    {"db.get_object_details store sale table",
     R"json({"basic":{"schema":"store","name":"sale","type":"table","comment":null},
         "columns":[
           {"name":"id","datatype":"int(11)","not_null":true,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
           {"name":"item_id","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
           {"name":"qty","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":"1"}],
         "constraints":[
           {"constraint_name":"PRIMARY","constraint_type":"PRIMARY KEY","column_name":"id"},
           {"constraint_name":"sale_ibfk_1","constraint_type":"FOREIGN KEY","column_name":"item_id"}],
         "references":[
           {"position":102,"name":"item","ref_column_names":"item_id",
            "reference_mapping":"{\"kind\":\"n:1\",\"constraint\":\"store.sale_ibfk_1\",\"to_many\":false,\"referenced_schema\":\"store\",\"referenced_table\":\"item\",\"column_mapping\":[{\"base\":\"item_id\",\"ref\":\"id\"}]}",
            "table_schema":"store","table_name":"sale"}]})json"},
    {"db.get_object_details store cheap view",
     R"json({"basic":{"schema":"store","name":"cheap","type":"view"},"columns":[{"name":"id","datatype":"int(11)"},{"name":"label","datatype":"varchar(40)"}]})json"},
    {"db.get_object_details store restock procedure",
     R"json({"basic":{"schema":"store","name":"restock","type":"procedure"},
         "parameters":[{"name":"n","mode":"IN","datatype":"int(11)","parameter_default":null},{"name":"done","mode":"OUT","datatype":"int(11)","parameter_default":null}],
         "returns":null})json"},
    {"db.get_object_details store price_of function",
     R"json({"basic":{"schema":"store","name":"price_of","type":"function"},
         "parameters":[{"name":"item","mode":"IN","datatype":"int(11)","parameter_default":null}],
         "returns":"decimal(10,2)"})json"},
    {"db.get_schema_columns store names=item", schema_columns({k_item_object})},
    {"db.get_schema_columns store names=item,sale", schema_columns({k_item_object, k_sale_object})},
    {"db.get_schema_columns store names=sale", schema_columns({k_sale_object})},
    {"db.get_schema_columns store names=gone", schema_columns({})},
};

// A caller answering from the table, noting each call.
struct Fake_server {
  std::vector<std::string> calls;
  std::string fail_on;  // a call key that fails
  bool permanent = false;
  bool schema_columns = true;  // false: refused for good, as without the tool
  bool all_types = true;       // false: object_type "all" refused, as by an older plugin
  std::map<std::string, std::string> extra;  // answers besides k_answers

  Tool_caller caller() {
    return [this](std::string_view tool, const std::string &arguments,
                  rapidjson::Document *out) -> std::optional<Tool_failure> {
      rapidjson::Document args;
      args.Parse(arguments.c_str());
      EXPECT_FALSE(args.HasParseError()) << arguments;
      std::string key(tool);
      for (const char *name : {"schema_name", "object_name", "object_type"}) {
        if (args.HasMember(name)) key += std::string(" ") + args[name].GetString();
      }
      if (args.HasMember("object_names")) {
        const char *sep = " names=";
        for (const auto &n : args["object_names"].GetArray()) {
          key += std::string(sep) + n.GetString();
          sep = ",";
        }
      }
      if (args.HasMember("limit")) key += " limit=" + std::to_string(args["limit"].GetUint64());
      if (args.HasMember("offset")) key += " offset=" + std::to_string(args["offset"].GetUint64());
      if (args.HasMember("name_prefix")) key += std::string(" prefix=") + args["name_prefix"].GetString();
      calls.push_back(key);
      if (tool == "db.get_schema_columns" && !schema_columns) {
        return Tool_failure{"the extension does not serve db.get_schema_columns", true};
      }
      if (!all_types && args.HasMember("object_type") && std::string_view(args["object_type"].GetString()) == "all") {
        return Tool_failure{"'all' is not a supported object type", true};
      }
      if (const auto it = extra.find(key); it != extra.end()) {
        out->Parse(it->second.c_str());
        return std::nullopt;
      }
      if (key == fail_on) return Tool_failure{"no such thing", permanent};
      const auto it = k_answers.find(key);
      if (it == k_answers.end()) return Tool_failure{"unexpected call " + key, true};
      out->Parse(it->second.c_str());
      EXPECT_FALSE(out->HasParseError()) << key;
      return std::nullopt;
    };
  }
};

// The reading of k_answers.
std::shared_ptr<const mdbls::Catalog> reading(Fake_server &server, Mcp_catalog_options &options) {
  std::string error;
  bool permanent = true;
  const auto snap = fetch_mcp_catalog(server.caller(), &error, &permanent, options);
  EXPECT_TRUE(snap) << error;
  server.calls.clear();
  return snap ? snap->catalog : nullptr;
}

// `catalog` with `keys` read.
std::shared_ptr<const mdbls::Catalog> read(Fake_server &server, Mcp_catalog_options &options,
                                           const std::shared_ptr<const mdbls::Catalog> &catalog,
                                           const std::vector<Object_key> &keys) {
  std::string error;
  bool permanent = true;
  options.catalog = catalog.get();
  const auto details = mdbls::fetch_mcp_details(server.caller(), keys, &error, &permanent, options);
  EXPECT_TRUE(details) << error;
  return details ? mdbls::apply_details(*catalog, *details) : catalog;
}

// A JSON list of `n` names of `type` (none: schemas).
std::string names(size_t n, const char *type = nullptr) {
  std::string out = "[";
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) out += ",";
    out += type == nullptr ? R"({"schema_name":"s)" + std::to_string(i) + R"(","schema_type":"User Schema"})"
                           : R"({"name":"t)" + std::to_string(i) + R"(","type":")" + type + R"("})";
  }
  return out + "]";
}

}  // namespace

TEST(Mcp_catalog, a_reading_reads_the_schema_names_only) {
  Fake_server server;
  std::string error;
  bool permanent = true;
  const auto snap = fetch_mcp_catalog(server.caller(), &error, &permanent);
  ASSERT_TRUE(snap) << error;
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.execute_sql", "db.list_schemas limit=1001"}));
  EXPECT_EQ(snap->server.sql_mode, "ANSI_QUOTES,STRICT_TRANS_TABLES");
  EXPECT_EQ(snap->server.version, "11.8.3-MariaDB");
  EXPECT_EQ(snap->server.version_id, 110803u);
  EXPECT_EQ(snap->server.current_schema, "store");
  EXPECT_EQ(snap->tables, 0u);

  const auto &catalog = *snap->catalog;
  EXPECT_FALSE(catalog.schema_listing().partial);
  ASSERT_EQ(catalog.schemas().size(), 3u);
  for (const auto &s : catalog.schemas()) {
    EXPECT_TRUE(s.empty()) << s.name;
    EXPECT_TRUE(s.listing.partial) << s.name;
    EXPECT_FALSE(s.listing.covers("table", "item")) << s.name;
  }
  EXPECT_EQ(catalog.find("store")->options,
            (std::vector<std::pair<std::string, std::string>>{{"comment", "the shop"}}));
  // Every schema is known, so a name not there is not a schema.
  EXPECT_FALSE(mdbls::still_wanted(catalog, listing_key("", "schema", "")));
  EXPECT_FALSE(mdbls::still_wanted(catalog, {"nowhere", "t", "table"}));
  EXPECT_TRUE(mdbls::still_wanted(catalog, {"store", "item", "table"}));
}

TEST(Mcp_catalog, more_schemas_than_a_page_leave_the_schema_list_partial) {
  Fake_server server;
  server.extra["db.list_schemas limit=1001"] = names(mdbls::k_list_page + 1);
  server.extra["db.list_schemas limit=1001 prefix=zz"] = R"json([{"schema_name":"zzz","schema_type":"User Schema"}])json";
  Mcp_catalog_options options;
  auto catalog = reading(server, options);
  ASSERT_TRUE(catalog);
  EXPECT_EQ(catalog->schemas().size(), mdbls::k_list_page);
  EXPECT_TRUE(catalog->schema_listing().partial);
  EXPECT_TRUE(mdbls::still_wanted(*catalog, listing_key("", "schema", "zz")));

  catalog = read(server, options, catalog, {listing_key("", "schema", "zz")});
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.list_schemas limit=1001 prefix=zz"});
  EXPECT_NE(catalog->find("zzz"), nullptr);
  EXPECT_TRUE(catalog->schema_listing().covers("schema", "zzy"));
  EXPECT_FALSE(catalog->schema_listing().covers("schema", "s5"));
  EXPECT_FALSE(mdbls::still_wanted(*catalog, listing_key("", "schema", "zz")));
}

TEST(Mcp_catalog, the_types_wanted_of_a_schema_are_listed_in_one_call) {
  Fake_server server;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", ""), listing_key("store", "view", "")});
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.list_objects store all limit=1001"});
  EXPECT_FALSE(state.no_all_types);
  const auto *store = catalog->find("store");
  // Every type came, as stubs.
  ASSERT_NE(store->table("item"), nullptr);
  EXPECT_TRUE(store->table("item")->stub);
  EXPECT_EQ(store->table("item")->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "for sale"}}));
  EXPECT_TRUE(store->view("cheap")->stub);
  ASSERT_NE(store->routine("restock", "procedure"), nullptr);
  EXPECT_TRUE(store->routine("price_of", "function")->stub);
  EXPECT_NE(store->trigger("sale_bi"), nullptr);
  EXPECT_NE(store->event("nightly"), nullptr);
  EXPECT_NE(store->sequence("item_seq"), nullptr);
  EXPECT_TRUE(store->listing.covers("procedure", "x"));
  EXPECT_FALSE(mdbls::still_wanted(*catalog, listing_key("store", "function", "p")));
  // Listed and not there: not looked for by name.
  EXPECT_FALSE(mdbls::still_wanted(*catalog, {"store", "gone", "table"}));
  // The other schemas stay as they were.
  EXPECT_TRUE(catalog->find("information_schema")->empty());
}

TEST(Mcp_catalog, without_all_types_a_call_per_type_wanted) {
  Fake_server server;
  server.all_types = false;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", ""), listing_key("store", "view", "")});
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.list_objects store all limit=1001",
                                                    "db.list_objects store table limit=1001",
                                                    "db.list_objects store view limit=1001"}));
  EXPECT_TRUE(state.no_all_types);
  const auto *store = catalog->find("store");
  EXPECT_EQ(store->tables.size(), 2u);
  EXPECT_EQ(store->views.size(), 1u);
  EXPECT_TRUE(store->routines.empty());
  EXPECT_TRUE(store->triggers.empty());
  EXPECT_TRUE(store->listing.covers("table", "x"));
  EXPECT_FALSE(store->listing.covers("procedure", "x"));

  // Known now: straight to the types.
  server.calls.clear();
  catalog = read(server, options, catalog,
                 {listing_key("store", "procedure", ""), listing_key("store", "function", "")});
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.list_objects store function limit=1001",
                                                    "db.list_objects store procedure limit=1001"}));
  EXPECT_EQ(catalog->find("store")->routines.size(), 2u);
}

TEST(Mcp_catalog, rows_without_a_type_mean_no_all_types) {
  Fake_server server;
  // An older tool listing tables whatever the type.
  server.extra["db.list_objects store all limit=1001"] = R"json([{"name":"item","comment":""}])json";
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "view", "")});
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.list_objects store all limit=1001",
                                                    "db.list_objects store view limit=1001"}));
  EXPECT_TRUE(state.no_all_types);
  EXPECT_TRUE(catalog->find("store")->tables.empty());
  EXPECT_EQ(catalog->find("store")->views.size(), 1u);
}

TEST(Mcp_catalog, a_schema_refused_with_all_is_no_fallback) {
  Fake_server server;
  server.all_types = false;
  server.fail_on = "db.list_objects store table limit=1001";
  server.permanent = true;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  options.catalog = catalog.get();
  std::string error;
  bool permanent = false;
  EXPECT_FALSE(mdbls::fetch_mcp_details(server.caller(), {listing_key("store", "table", "")}, &error,
                                        &permanent, options));
  EXPECT_EQ(error, "db.list_objects: 'all' is not a supported object type");
  EXPECT_TRUE(permanent);
  EXPECT_FALSE(state.no_all_types);
}

TEST(Mcp_catalog, a_failure_that_may_pass_after_a_refusal_of_all_stands) {
  Fake_server server;
  server.all_types = false;
  server.fail_on = "db.list_objects store table limit=1001";
  server.permanent = false;  // a lost connection
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  options.catalog = catalog.get();
  std::string error;
  bool permanent = true;
  EXPECT_FALSE(mdbls::fetch_mcp_details(server.caller(), {listing_key("store", "table", "")}, &error,
                                        &permanent, options));
  EXPECT_EQ(error, "db.list_objects: no such thing");
  EXPECT_FALSE(permanent);
  EXPECT_FALSE(state.no_all_types);  // asked again next time
}

TEST(Mcp_catalog, a_listing_by_prefix_covers_that_prefix) {
  Fake_server server;
  Mcp_catalog_options options;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", "it")});
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.list_objects store all limit=1001 prefix=it"});
  const auto *store = catalog->find("store");
  EXPECT_NE(store->table("item"), nullptr);
  EXPECT_NE(store->sequence("item_seq"), nullptr);
  EXPECT_TRUE(store->listing.covers("view", "ITEMS"));
  EXPECT_FALSE(store->listing.covers("table", "sale"));
  EXPECT_TRUE(mdbls::still_wanted(*catalog, listing_key("store", "table", "")));
  EXPECT_FALSE(mdbls::still_wanted(*catalog, listing_key("store", "table", "item")));
}

TEST(Mcp_catalog, a_listing_of_more_than_a_page_covers_nothing) {
  Fake_server server;
  server.extra["db.list_objects store all limit=1001"] = names(mdbls::k_list_page + 1, "table");
  Mcp_catalog_options options;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", "")});
  const auto *store = catalog->find("store");
  EXPECT_EQ(store->tables.size(), mdbls::k_list_page);
  EXPECT_FALSE(store->listing.covers("table", "t1"));
  EXPECT_TRUE(mdbls::still_wanted(*catalog, listing_key("store", "table", "")));
}

TEST(Mcp_catalog, a_complete_listing_drops_what_is_gone) {
  Fake_server server;
  Mcp_catalog_options options;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", "")});
  ASSERT_NE(catalog->find("store")->table("sale"), nullptr);
  server.extra["db.list_objects store all limit=1001"] =
      R"json([{"name":"item","type":"table"},{"name":"cheap","type":"view"}])json";
  // Read again as a refresh does: the listing is not covered there.
  std::vector<mdbls::Schema> schemas = catalog->schemas();
  for (auto &s : schemas) s.listing = {true, {}};
  catalog = std::make_shared<const mdbls::Catalog>(mdbls::Catalog::from_schemas(std::move(schemas)));
  catalog = read(server, options, catalog, {listing_key("store", "table", "")});
  const auto *store = catalog->find("store");
  EXPECT_EQ(store->table("sale"), nullptr);
  EXPECT_NE(store->table("item"), nullptr);
  EXPECT_EQ(store->routine("restock"), nullptr);
}

TEST(Mcp_catalog, tables_and_views_are_read_by_name_listed_or_not) {
  Fake_server server;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  // Not listed: read by name, with no listing first.
  catalog = read(server, options, catalog, {{"store", "item", "table"}, {"store", "sale", "table"}});
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.get_schema_columns store names=item,sale"});
  const auto *store = catalog->find("store");
  const auto *item = store->table("item");
  ASSERT_NE(item, nullptr);
  EXPECT_FALSE(item->stub);
  ASSERT_EQ(item->columns.size(), 3u);
  EXPECT_TRUE(item->columns[0].auto_increment);
  EXPECT_EQ(item->columns[1].collation, "utf8mb4_uca1400_ai_ci");
  EXPECT_EQ(item->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "for sale"}}));
  ASSERT_EQ(item->indexes.size(), 2u);
  EXPECT_EQ(item->indexes[0].kind, "primary");
  EXPECT_EQ(item->indexes[1].name, "label");
  const auto *sale = store->table("sale");
  ASSERT_EQ(sale->foreign_keys.size(), 1u);
  EXPECT_EQ(sale->foreign_keys[0].ref_table, "item");
  EXPECT_EQ(sale->foreign_keys[0].ref_columns, std::vector<std::string>{"id"});
  // Nothing else was read.
  EXPECT_EQ(store->tables.size(), 2u);
  EXPECT_TRUE(store->views.empty());
  EXPECT_TRUE(store->listing.partial);

  // A name not there is just not described, and stays wanted for the
  // live catalog to note.
  server.calls.clear();
  catalog = read(server, options, catalog, {{"store", "gone", "table"}});
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.get_schema_columns store names=gone"});
  EXPECT_TRUE(mdbls::still_wanted(*catalog, {"store", "gone", "table"}));
}

TEST(Mcp_catalog, without_schema_columns_details_take_a_call_each) {
  Fake_server server;
  server.schema_columns = false;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  catalog = read(server, options, catalog, {listing_key("store", "table", "")});
  server.calls.clear();

  // item only: sale is known to point at it before sale is read.
  catalog = read(server, options, catalog, {{"store", "item", "table"}});
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.get_schema_columns store names=item",
                                                    "db.get_object_details store item table"}));
  EXPECT_TRUE(state.no_schema_columns);
  const auto *store = catalog->find("store");
  const auto *item = store->table("item");
  ASSERT_NE(item, nullptr);
  EXPECT_FALSE(item->stub);
  ASSERT_EQ(item->columns.size(), 3u);
  EXPECT_EQ(item->columns[0].type, "int(11)");
  EXPECT_FALSE(item->columns[0].nullable);
  EXPECT_TRUE(item->columns[0].auto_increment);
  EXPECT_FALSE(item->columns[0].default_value);
  EXPECT_FALSE(item->columns[0].comment);
  EXPECT_EQ(item->columns[1].comment, "shown to buyers");
  EXPECT_EQ(item->columns[1].default_value, "'none'");
  EXPECT_EQ(item->columns[1].collation, "utf8mb4_uca1400_ai_ci");
  EXPECT_TRUE(item->columns[2].nullable);
  ASSERT_EQ(item->indexes.size(), 2u);
  EXPECT_EQ(item->indexes[0].kind, "primary");
  EXPECT_EQ(item->indexes[0].columns(), std::vector<std::string>{"id"});
  EXPECT_EQ(item->indexes[1].kind, "unique");
  EXPECT_EQ(item->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "for sale"}}));
  EXPECT_TRUE(item->foreign_keys.empty());
  const auto *sale = store->table("sale");
  ASSERT_NE(sale, nullptr);
  EXPECT_TRUE(sale->stub);
  ASSERT_EQ(sale->foreign_keys.size(), 1u);
  EXPECT_EQ(sale->foreign_keys[0].name, "sale_ibfk_1");
  EXPECT_EQ(sale->foreign_keys[0].columns, std::vector<std::string>{"item_id"});
  EXPECT_EQ(sale->foreign_keys[0].ref_table, "item");
  EXPECT_EQ(sale->foreign_keys[0].ref_columns, std::vector<std::string>{"id"});

  // The rest: sale's own key once, though item pointed it out too.  The
  // tool is not asked for again.
  server.calls.clear();
  catalog = read(server, options, catalog,
                 {{"store", "sale", "table"},
                  {"store", "cheap", "view"},
                  {"store", "restock", "procedure"},
                  {"store", "price_of", "function"}});
  for (const auto &call : server.calls) EXPECT_EQ(call.find("db.get_schema_columns"), std::string::npos);
  store = catalog->find("store");
  sale = store->table("sale");
  EXPECT_FALSE(sale->stub);
  EXPECT_FALSE(sale->columns[0].nullable);  // not_null as a boolean
  EXPECT_EQ(sale->columns[2].default_value, "1");
  ASSERT_EQ(sale->indexes.size(), 1u);  // the FOREIGN KEY constraint is no index
  ASSERT_EQ(sale->foreign_keys.size(), 1u);
  EXPECT_EQ(sale->foreign_keys[0].ref_schema, "store");
  const auto *cheap = store->view("cheap");
  EXPECT_FALSE(cheap->stub);
  EXPECT_EQ(cheap->columns, (std::vector<std::string>{"id", "label"}));
  const auto *restock = store->routine("restock", "procedure");
  EXPECT_FALSE(restock->stub);
  EXPECT_EQ(restock->parameter_list(), "IN n int(11), OUT done int(11)");
  EXPECT_EQ(restock->returns, "");
  EXPECT_EQ(store->routine("price_of", "function")->returns, "decimal(10,2)");
}

TEST(Mcp_catalog, without_schema_columns_a_table_not_listed_is_looked_for_first) {
  Fake_server server;
  server.schema_columns = false;
  server.extra["db.list_objects store table limit=1001 prefix=item"] = R"json([{"name":"item"},{"name":"items"}])json";
  server.extra["db.list_objects store view limit=1001 prefix=item"] = "[]";
  server.extra["db.list_objects store table limit=1001 prefix=gone"] = "[]";
  server.extra["db.list_objects store view limit=1001 prefix=gone"] = "[]";
  mdbls::Mcp_connection_state state;
  state.no_schema_columns = true;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  state.no_schema_columns = true;  // the reading cleared it
  catalog = read(server, options, catalog, {{"store", "item", "table"}, {"store", "gone", "table"}});
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.list_objects store table limit=1001 prefix=item",
                                                    "db.list_objects store view limit=1001 prefix=item",
                                                    "db.list_objects store table limit=1001 prefix=gone",
                                                    "db.list_objects store view limit=1001 prefix=gone",
                                                    "db.get_object_details store item table"}));
  const auto *store = catalog->find("store");
  EXPECT_FALSE(store->table("item")->stub);
  EXPECT_TRUE(store->table("items")->stub);
  EXPECT_FALSE(mdbls::still_wanted(*catalog, {"store", "gone", "table"}));
}

TEST(Mcp_catalog, a_failure_of_schema_columns_that_may_pass_is_no_fallback) {
  Fake_server server;
  server.fail_on = "db.get_schema_columns store names=item";
  server.permanent = false;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  options.catalog = catalog.get();
  std::string error;
  bool permanent = true;
  EXPECT_FALSE(mdbls::fetch_mcp_details(server.caller(), {{"store", "item", "table"}}, &error, &permanent, options));
  EXPECT_EQ(error, "db.get_schema_columns: no such thing");
  EXPECT_FALSE(permanent);
  EXPECT_FALSE(state.no_schema_columns);
  EXPECT_EQ(server.calls.size(), 1u);
}

TEST(Mcp_catalog, a_schema_not_there_reads_nothing_and_fails_nothing_else) {
  Fake_server server;
  server.all_types = false;
  server.fail_on = "db.list_objects nowhere table limit=1001";
  server.permanent = true;
  server.extra["db.get_schema_columns store names=sale"] = schema_columns({k_sale_object});
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  auto catalog = reading(server, options);
  // "nowhere" is not in the catalog: the schema list may be partial.
  catalog = read(server, options, catalog, {listing_key("nowhere", "table", ""), {"store", "sale", "table"}});
  EXPECT_FALSE(catalog->find("store")->table("sale")->stub);
  EXPECT_EQ(catalog->find("nowhere"), nullptr);
  EXPECT_FALSE(state.no_all_types);
  EXPECT_FALSE(state.no_schema_columns);
}

TEST(Mcp_catalog, a_failed_call_ends_the_reading_with_its_reason) {
  Fake_server server;
  server.fail_on = "db.list_schemas limit=1001";
  server.permanent = true;
  std::string error;
  bool permanent = false;
  EXPECT_FALSE(fetch_mcp_catalog(server.caller(), &error, &permanent));
  EXPECT_EQ(error, "db.list_schemas: no such thing");
  EXPECT_TRUE(permanent);
}

TEST(Mcp_catalog, cancelled_between_calls) {
  Fake_server server;
  Mcp_catalog_options options;
  int calls = 0;
  options.cancelled = [&] { return ++calls > 1; };
  std::string error;
  bool permanent = true;
  EXPECT_FALSE(fetch_mcp_catalog(server.caller(), &error, &permanent, options));
  EXPECT_EQ(error, "cancelled");
  EXPECT_FALSE(permanent);
  EXPECT_EQ(server.calls.size(), 1u);
}
