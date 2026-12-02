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

// The answers of a server with one user schema and one system schema, by
// tool and the arguments that matter.
const std::map<std::string, std::string> k_answers = {
    {"db.execute_sql",
     R"json({"result_sets":[{"columns":["sql_mode","version","schema_name"],"rows":[{"sql_mode":"ANSI_QUOTES,STRICT_TRANS_TABLES","version":"11.8.3-MariaDB","schema_name":"store"}]}]})json"},
    {"db.list_schemas",
     R"json([{"schema_name":"information_schema","schema_type":"System Information Schema","schema_comment":""},
         {"schema_name":"performance_schema","schema_type":"User Schema","schema_comment":""},
         {"schema_name":"store","schema_type":"User Schema","schema_comment":"the shop"}])json"},
    {"db.list_objects information_schema table", R"json([{"name":"TABLES","comment":""}])json"},
    {"db.list_objects information_schema view", R"json([])json"},
    {"db.list_objects store table", R"json([{"name":"item","comment":"for sale"},{"name":"sale","comment":""}])json"},
    {"db.list_objects store view", R"json([{"name":"cheap","comment":"VIEW"}])json"},
    {"db.list_objects store procedure", R"json([{"name":"restock"}])json"},
    {"db.list_objects store function", R"json([{"name":"price_of"}])json"},
    {"db.list_objects store trigger", R"json([{"name":"sale_bi"}])json"},
    {"db.list_objects store event", R"json([{"name":"nightly"}])json"},
    {"db.list_objects store sequence", R"json([{"name":"item_seq","datatype":"bigint(20)"}])json"},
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
    // The whole schema, as db.get_schema_columns describes it.
    {"db.get_schema_columns store limit=100",
     R"json({"schema":"store","has_more_pages":false,"objects":[
         {"name":"cheap","type":"view","comment":"VIEW","columns":[{"name":"id","datatype":"int(11)"},{"name":"label","datatype":"varchar(40)"}]},
         {"name":"item","type":"table","comment":"for sale",
          "columns":[
            {"name":"id","datatype":"int(11)","not_null":1,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":"auto_inc","comment":"","column_default":null,"charset":null,"collation":null},
            {"name":"label","datatype":"varchar(40)","not_null":1,"is_primary":0,"is_unique":1,"is_generated":0,"id_generation":null,"comment":"shown to buyers","column_default":"'none'","charset":"utf8mb4","collation":"utf8mb4_uca1400_ai_ci"},
            {"name":"price","datatype":"decimal(10,2)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null,"charset":null,"collation":null}],
          "keys":[{"name":"PRIMARY","type":"PRIMARY KEY","columns":["id"]},{"name":"label","type":"UNIQUE","columns":["label"]}],
          "foreign_keys":[]},
         {"name":"sale","type":"table","comment":"",
          "columns":[
            {"name":"id","datatype":"int(11)","not_null":true,"is_primary":1,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
            {"name":"item_id","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":null},
            {"name":"qty","datatype":"int(11)","not_null":0,"is_primary":0,"is_unique":0,"is_generated":0,"id_generation":null,"comment":"","column_default":"1"}],
          "keys":[{"name":"PRIMARY","type":"PRIMARY KEY","columns":["id"]}],
          "foreign_keys":[{"name":"sale_ibfk_1","columns":["item_id"],"referenced_schema":"store","referenced_table":"item","referenced_columns":["id"]}]}]})json"},
    {"db.get_schema_columns store names=sale",
     R"json({"schema":"store","objects":[
         {"name":"sale","type":"table","comment":"","columns":[{"name":"id","datatype":"int(11)","not_null":1}],
          "keys":[{"name":"PRIMARY","type":"PRIMARY KEY","columns":["id"]}],
          "foreign_keys":[{"name":"sale_ibfk_1","columns":["item_id"],"referenced_schema":"store","referenced_table":"item","referenced_columns":["id"]}]}]})json"},
    {"db.get_object_details store sale_bi trigger",
     R"json({"basic":{"schema":"store","name":"sale_bi","type":"trigger"},
         "details":{"event_manipulation":"INSERT","action_timing":"BEFORE","table_schema":"store","table_name":"sale"}})json"},
};

// A caller answering from the table, noting each call.
struct Fake_server {
  std::vector<std::string> calls;
  std::string fail_on;  // a call key that fails
  bool permanent = false;
  bool schema_columns = true;  // false: refused for good, as without the tool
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
      calls.push_back(key);
      if (tool == "db.get_schema_columns" && !schema_columns) {
        return Tool_failure{"the extension does not serve db.get_schema_columns", true};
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

// A catalog whose schema `store` has `tables` stub tables.
std::shared_ptr<const mdbls::Catalog> store_catalog(size_t tables) {
  mdbls::Schema s;
  s.name = "store";
  for (size_t i = 0; i < tables; ++i) {
    mdbls::Table t;
    t.name = "t" + std::to_string(i);
    t.stub = true;
    s.tables.push_back(t);
  }
  return std::make_shared<const mdbls::Catalog>(mdbls::Catalog::from_schemas({s}));
}

}  // namespace

TEST(Mcp_catalog, a_reading_lists_names_and_leaves_details_for_later) {
  Fake_server server;
  std::string error;
  bool permanent = true;
  const auto snap = fetch_mcp_catalog(server.caller(), &error, &permanent);
  ASSERT_TRUE(snap) << error;
  EXPECT_EQ(snap->server.sql_mode, "ANSI_QUOTES,STRICT_TRANS_TABLES");
  EXPECT_EQ(snap->server.version, "11.8.3-MariaDB");
  EXPECT_EQ(snap->server.version_id, 110803u);
  EXPECT_EQ(snap->server.current_schema, "store");
  EXPECT_EQ(snap->tables, 3u);
  EXPECT_EQ(snap->columns, 0u);
  // No object was asked about.
  for (const auto &call : server.calls) {
    EXPECT_EQ(call.find("db.get_object_details"), std::string::npos) << call;
    EXPECT_EQ(call.find("db.list_objects information_schema procedure"), std::string::npos) << call;
  }

  // performance_schema is left out; a system schema lists tables and views.
  ASSERT_EQ(snap->catalog->schemas().size(), 2u);
  EXPECT_EQ(snap->catalog->find("performance_schema"), nullptr);
  const auto *is = snap->catalog->find("information_schema");
  ASSERT_NE(is, nullptr);
  ASSERT_EQ(is->tables.size(), 1u);
  EXPECT_EQ(is->tables[0].name, "TABLES");
  EXPECT_FALSE(is->tables[0].stub);  // no details to come either

  const auto *store = snap->catalog->find("store");
  ASSERT_NE(store, nullptr);
  EXPECT_EQ(store->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "the shop"}}));
  const auto *item = store->table("item");
  ASSERT_NE(item, nullptr);
  EXPECT_TRUE(item->stub);
  EXPECT_TRUE(item->columns.empty());
  EXPECT_EQ(item->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "for sale"}}));
  ASSERT_NE(store->view("cheap"), nullptr);
  EXPECT_TRUE(store->view("cheap")->stub);
  ASSERT_EQ(store->routines.size(), 2u);
  EXPECT_TRUE(store->routines[0].stub);
  EXPECT_EQ(store->routines[0].kind, "procedure");
  EXPECT_EQ(store->routines[1].kind, "function");
  ASSERT_EQ(store->triggers.size(), 1u);
  EXPECT_EQ(store->triggers[0].name, "sale_bi");
  EXPECT_EQ(store->events.size(), 1u);
  EXPECT_EQ(store->sequences.size(), 1u);
}

TEST(Mcp_catalog, without_schema_columns_details_take_a_call_each) {
  Fake_server server;
  server.schema_columns = false;
  std::string error;
  bool permanent = true;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  const auto snap = fetch_mcp_catalog(server.caller(), &error, &permanent, options);
  ASSERT_TRUE(snap) << error;
  options.catalog = snap->catalog.get();
  server.calls.clear();

  // item only: sale is known to point at it before sale is read.
  auto details = mdbls::fetch_mcp_details(server.caller(), {{"store", "item", "table"}}, &error,
                                          &permanent, options);
  ASSERT_TRUE(details) << error;
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.get_schema_columns store limit=100",
                                                    "db.get_object_details store item table"}));
  EXPECT_TRUE(state.no_schema_columns);
  EXPECT_TRUE(details->fill.empty());
  auto catalog = mdbls::apply_details(*snap->catalog, *details);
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
  details = mdbls::fetch_mcp_details(server.caller(),
                                     {{"store", "sale", "table"},
                                      {"store", "cheap", "view"},
                                      {"store", "restock", "procedure"},
                                      {"store", "price_of", "function"}},
                                     &error, &permanent, options);
  ASSERT_TRUE(details) << error;
  for (const auto &call : server.calls) EXPECT_EQ(call.find("db.get_schema_columns"), std::string::npos);
  catalog = mdbls::apply_details(*catalog, *details);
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
  ASSERT_EQ(store->routines.size(), 2u);
  EXPECT_FALSE(store->routines[0].stub);
  EXPECT_EQ(store->routines[0].parameter_list(), "IN n int(11), OUT done int(11)");
  EXPECT_EQ(store->routines[0].returns, "");
  EXPECT_EQ(store->routines[1].returns, "decimal(10,2)");
}

TEST(Mcp_catalog, a_small_schema_is_described_whole_in_one_call) {
  Fake_server server;
  std::string error;
  bool permanent = true;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  const auto snap = fetch_mcp_catalog(server.caller(), &error, &permanent, options);
  ASSERT_TRUE(snap) << error;
  options.catalog = snap->catalog.get();
  server.calls.clear();

  auto details = mdbls::fetch_mcp_details(server.caller(),
                                          {{"store", "item", "table"}, {"store", "restock", "procedure"}},
                                          &error, &permanent, options);
  ASSERT_TRUE(details) << error;
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.get_schema_columns store limit=100",
                                                    "db.get_object_details store restock procedure"}));
  EXPECT_TRUE(details->fill.empty());
  const auto catalog = mdbls::apply_details(*snap->catalog, *details);
  const auto *store = catalog->find("store");
  const auto *item = store->table("item");
  EXPECT_FALSE(item->stub);
  ASSERT_EQ(item->columns.size(), 3u);
  EXPECT_TRUE(item->columns[0].auto_increment);
  EXPECT_EQ(item->columns[1].collation, "utf8mb4_uca1400_ai_ci");
  EXPECT_EQ(item->options, (std::vector<std::pair<std::string, std::string>>{{"comment", "for sale"}}));
  ASSERT_EQ(item->indexes.size(), 2u);
  EXPECT_EQ(item->indexes[0].kind, "primary");
  EXPECT_EQ(item->indexes[0].columns(), std::vector<std::string>{"id"});
  EXPECT_EQ(item->indexes[1].kind, "unique");
  EXPECT_EQ(item->indexes[1].name, "label");
  // The others came along.
  const auto *sale = store->table("sale");
  EXPECT_FALSE(sale->stub);
  ASSERT_EQ(sale->foreign_keys.size(), 1u);
  EXPECT_EQ(sale->foreign_keys[0].name, "sale_ibfk_1");
  EXPECT_EQ(sale->foreign_keys[0].columns, std::vector<std::string>{"item_id"});
  EXPECT_EQ(sale->foreign_keys[0].ref_schema, "store");
  EXPECT_EQ(sale->foreign_keys[0].ref_table, "item");
  EXPECT_EQ(sale->foreign_keys[0].ref_columns, std::vector<std::string>{"id"});
  EXPECT_TRUE(sale->options.empty());
  EXPECT_FALSE(store->view("cheap")->stub);
  EXPECT_EQ(store->view("cheap")->columns, (std::vector<std::string>{"id", "label"}));
  EXPECT_FALSE(store->routines[0].stub);
}

TEST(Mcp_catalog, a_schema_grown_past_a_page_is_read_page_by_page) {
  Fake_server server;
  server.extra["db.get_schema_columns store limit=100"] =
      R"json({"schema":"store","has_more_pages":true,"objects":[{"name":"item","type":"table","columns":[]}]})json";
  server.extra["db.get_schema_columns store limit=100 offset=100"] =
      R"json({"schema":"store","has_more_pages":false,"objects":[{"name":"sale","type":"table","columns":[]}]})json";
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  const auto store = store_catalog(3);
  options.catalog = store.get();
  std::string error;
  bool permanent = true;
  const auto details =
      mdbls::fetch_mcp_details(server.caller(), {{"store", "sale", "table"}}, &error, &permanent, options);
  ASSERT_TRUE(details) << error;
  EXPECT_EQ(server.calls, (std::vector<std::string>{"db.get_schema_columns store limit=100",
                                                    "db.get_schema_columns store limit=100 offset=100"}));
  EXPECT_EQ(details->tables.size(), 2u);
}

TEST(Mcp_catalog, a_big_schema_is_described_by_name_and_left_to_fill) {
  Fake_server server;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  const auto store = store_catalog(mdbls::k_schema_columns_page + 1);
  options.catalog = store.get();
  std::string error;
  bool permanent = true;
  const auto details =
      mdbls::fetch_mcp_details(server.caller(), {{"store", "sale", "table"}}, &error, &permanent, options);
  ASSERT_TRUE(details) << error;
  EXPECT_EQ(server.calls, std::vector<std::string>{"db.get_schema_columns store names=sale"});
  ASSERT_EQ(details->tables.size(), 1u);
  EXPECT_EQ(details->tables[0].second.name, "sale");
  EXPECT_EQ(details->fill, std::vector<std::string>{"store"});
  EXPECT_FALSE(state.no_schema_columns);
}

TEST(Mcp_catalog, a_failure_of_schema_columns_that_may_pass_is_no_fallback) {
  Fake_server server;
  server.fail_on = "db.get_schema_columns store limit=100";
  server.permanent = false;
  mdbls::Mcp_connection_state state;
  Mcp_catalog_options options;
  options.state = &state;
  const auto store = store_catalog(3);
  options.catalog = store.get();
  std::string error;
  bool permanent = true;
  EXPECT_FALSE(mdbls::fetch_mcp_details(server.caller(), {{"store", "item", "table"}}, &error, &permanent, options));
  EXPECT_EQ(error, "db.get_schema_columns: no such thing");
  EXPECT_FALSE(permanent);
  EXPECT_FALSE(state.no_schema_columns);
  EXPECT_EQ(server.calls.size(), 1u);
}

TEST(Mcp_catalog, a_failed_call_ends_the_reading_with_its_reason) {
  Fake_server server;
  server.fail_on = "db.list_objects store view";
  server.permanent = true;
  std::string error;
  bool permanent = false;
  EXPECT_FALSE(fetch_mcp_catalog(server.caller(), &error, &permanent));
  EXPECT_EQ(error, "db.list_objects: no such thing");
  EXPECT_TRUE(permanent);
  // Nothing after the failure was asked.
  EXPECT_EQ(server.calls.back(), "db.list_objects store view");
}

TEST(Mcp_catalog, cancelled_between_calls) {
  Fake_server server;
  Mcp_catalog_options options;
  int calls = 0;
  options.cancelled = [&] { return ++calls > 3; };
  std::string error;
  bool permanent = true;
  EXPECT_FALSE(fetch_mcp_catalog(server.caller(), &error, &permanent, options));
  EXPECT_EQ(error, "cancelled");
  EXPECT_FALSE(permanent);
  EXPECT_EQ(server.calls.size(), 3u);
}
