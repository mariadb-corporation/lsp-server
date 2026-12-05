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

#include "mdbls/live_catalog.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

#include "mdbls/lsp/server.h"
#include "catalog_builder.h"
#include "text_util.h"

#if MDBLS_WITH_CLIENT
#include <mysql.h>
#endif

namespace mdbls {

bool live_connections_supported() { return MDBLS_WITH_CLIENT != 0; }

namespace {

// Overwrites a password before its memory is given back.
void wipe(std::string &s) {
  volatile char *p = s.data();
  for (size_t i = 0; i < s.size(); ++i) p[i] = 0;
  s.clear();
}

}  // namespace

#if MDBLS_WITH_CLIENT

namespace {

void library_init() {
  static const bool done = [] {
    mysql_library_init(0, nullptr, nullptr);
    return true;
  }();
  (void)done;
}

class Session {
 public:
  Session() {
    library_init();
    mysql_thread_init();
    m_ = mysql_init(nullptr);
  }
  ~Session() {
    if (m_ != nullptr) mysql_close(m_);
    mysql_thread_end();
  }
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;

  MYSQL *get() const { return m_; }
  std::string error() const { return m_ == nullptr ? "out of memory" : mysql_error(m_); }

  // Runs `sql`; `row` gets each row (its fields, nullptr for NULL).
  template <typename F>
  bool query(const char *sql, F &&row) {
    if (mysql_real_query(m_, sql, static_cast<unsigned long>(std::strlen(sql))) != 0) return false;
    MYSQL_RES *res = mysql_use_result(m_);
    if (res == nullptr) return mysql_field_count(m_) == 0;
    const unsigned n = mysql_num_fields(res);
    while (MYSQL_ROW r = mysql_fetch_row(res)) {
      unsigned long *lengths = mysql_fetch_lengths(res);
      std::vector<std::optional<std::string>> fields(n);
      for (unsigned i = 0; i < n; ++i) {
        if (r[i] != nullptr) fields[i] = std::string(r[i], lengths[i]);
      }
      row(fields);
    }
    const bool ok = mysql_errno(m_) == 0;
    mysql_free_result(res);
    return ok;
  }

 private:
  MYSQL *m_ = nullptr;
};

using Row = std::vector<std::optional<std::string>>;

std::string str(const Row &r, size_t i) { return i < r.size() && r[i] ? *r[i] : std::string(); }

constexpr const char *k_not_performance = " <> 'performance_schema'";

}  // namespace

std::optional<Live_snapshot> fetch_live_catalog(const Connection_uri &uri, std::string password,
                                                std::string *error, const Session_options &options,
                                                bool *login_refused) {
  if (login_refused != nullptr) *login_refused = false;
  auto fail = [&](const std::string &e) -> std::optional<Live_snapshot> {
    wipe(password);
    if (error != nullptr) *error = e;
    return std::nullopt;
  };
  if (is_ssh_scheme(uri.scheme)) return fail(ssh_tunnel_refusal(uri.scheme));
  if (!is_protocol_scheme(uri.scheme)) return fail("scheme " + uri.scheme + ":// is not supported");
  Session s;
  MYSQL *m = s.get();
  if (m == nullptr) return fail("out of memory");

  unsigned int connect_timeout = options.connect_timeout_s;
  unsigned int read_timeout = options.read_timeout_s;
  mysql_options(m, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
  mysql_options(m, MYSQL_OPT_READ_TIMEOUT, &read_timeout);
  mysql_options(m, MYSQL_OPT_WRITE_TIMEOUT, &read_timeout);
  mysql_options(m, MYSQL_SET_CHARSET_NAME, "utf8mb4");

  // TLS: libmariadb has no ssl-mode option.  TLS is attempted when
  // MYSQL_OPT_SSL_ENFORCE is set, and the server certificate verified when
  // MYSQL_OPT_SSL_VERIFY_SERVER_CERT is; without verification it goes on
  // without TLS when the server offers none (PREFERRED).  REQUIRED is
  // checked after connecting.  As rest-daemon's MySQLSession does.
  std::string mode = "PREFERRED";
  if (const std::string *v = uri.option("ssl-mode")) mode = upper(*v);
  if (mode != "DISABLED" && mode != "PREFERRED" && mode != "REQUIRED" && mode != "VERIFY_CA" &&
      mode != "VERIFY_IDENTITY") {
    return fail("ssl-mode " + mode + " is not one of DISABLED, PREFERRED, REQUIRED, VERIFY_CA, "
                "VERIFY_IDENTITY");
  }
  for (const auto &[key, opt] : std::initializer_list<std::pair<const char *, mysql_option>>{
           {"ssl-ca", MYSQL_OPT_SSL_CA},
           {"ssl-capath", MYSQL_OPT_SSL_CAPATH},
           {"ssl-cert", MYSQL_OPT_SSL_CERT},
           {"ssl-key", MYSQL_OPT_SSL_KEY},
           {"ssl-cipher", MYSQL_OPT_SSL_CIPHER}}) {
    if (const std::string *v = uri.option(key)) mysql_options(m, opt, v->c_str());
  }
  const my_bool verify = mode == "VERIFY_CA" || mode == "VERIFY_IDENTITY";
  const my_bool enforce = mode != "DISABLED";
  mysql_options(m, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
  mysql_options(m, MYSQL_OPT_SSL_ENFORCE, &enforce);

  const char *host = uri.socket.empty() ? uri.host.c_str() : "localhost";
  const char *socket = uri.socket.empty() ? nullptr : uri.socket.c_str();
  const unsigned port = uri.port.value_or(uri.socket.empty() ? 3306 : 0);
  const char *user = uri.user.empty() ? nullptr : uri.user.c_str();
  const char *schema = uri.schema.empty() ? nullptr : uri.schema.c_str();
  const bool connected = mysql_real_connect(m, host, user, password.c_str(), schema, port, socket,
                                            CLIENT_MULTI_RESULTS) != nullptr;
  wipe(password);
  if (!connected) {
    // ER_ACCESS_DENIED_ERROR, ER_ACCESS_DENIED_NO_PASSWORD_ERROR
    const unsigned code = mysql_errno(m);
    if (login_refused != nullptr) *login_refused = code == 1045 || code == 1698;
    return fail("cannot connect: " + s.error());
  }
  if (mode == "REQUIRED" && mysql_get_ssl_cipher(m) == nullptr) {
    return fail("ssl-mode REQUIRED, but the server offers no TLS");
  }

  Live_snapshot snap;
  if (!s.query("SET SESSION TRANSACTION READ ONLY", [](const Row &) {})) {
    return fail("cannot make the session read-only: " + s.error());
  }
  if (!s.query("SELECT @@sql_mode, VERSION(), DATABASE()", [&](const Row &r) {
        snap.server.sql_mode = str(r, 0);
        snap.server.version = str(r, 1);
        snap.server.current_schema = str(r, 2);
      })) {
    return fail("cannot read the server's sql_mode and version: " + s.error());
  }
  snap.server.version_id = lsp::parse_server_version(snap.server.version);

  Catalog_builder b;
  auto run = [&](const std::string &sql, auto &&row) {
    if (options.cancelled && options.cancelled()) throw std::runtime_error("cancelled");
    if (!s.query(sql.c_str(), row)) throw std::runtime_error(s.error());
  };
  try {
    run(std::string("SELECT SCHEMA_NAME, DEFAULT_CHARACTER_SET_NAME, DEFAULT_COLLATION_NAME "
                    "FROM information_schema.SCHEMATA WHERE SCHEMA_NAME") +
            k_not_performance + " ORDER BY SCHEMA_NAME",
        [&](const Row &r) {
          Schema &sc = b.schema(str(r, 0));
          if (r[1]) sc.options.emplace_back("charset", *r[1]);
          if (r[2]) sc.options.emplace_back("collation", *r[2]);
        });
    run(std::string("SELECT TABLE_SCHEMA, TABLE_NAME, TABLE_TYPE, ENGINE, TABLE_COMMENT "
                    "FROM information_schema.TABLES WHERE TABLE_SCHEMA") +
            k_not_performance + " ORDER BY TABLE_SCHEMA, TABLE_NAME",
        [&](const Row &r) {
          const std::string sname = str(r, 0), name = str(r, 1), type = str(r, 2);
          Schema &sc = b.schema(sname);
          const size_t si = b.schema_index[sname];
          if (type == "VIEW" || type == "SYSTEM VIEW") {
            View v;
            v.name = name;
            b.view_index[{sname, name}] = {si, sc.views.size()};
            sc.views.push_back(std::move(v));
          } else if (type == "SEQUENCE") {
            sc.sequences.emplace_back().name = name;
          } else {
            Table t;
            t.name = name;
            t.temporary = type == "TEMPORARY";
            if (r[3] && !r[3]->empty()) t.options.emplace_back("engine", *r[3]);
            if (r[4] && !r[4]->empty()) t.options.emplace_back("comment", *r[4]);
            b.table_index[{sname, name}] = {si, sc.tables.size()};
            sc.tables.push_back(std::move(t));
          }
        });
    run(std::string("SELECT TABLE_SCHEMA, TABLE_NAME, COLUMN_NAME, COLUMN_TYPE, IS_NULLABLE, "
                    "COLUMN_DEFAULT, EXTRA, COLUMN_COMMENT, COLLATION_NAME, GENERATION_EXPRESSION "
                    "FROM information_schema.COLUMNS WHERE TABLE_SCHEMA") +
            k_not_performance + " ORDER BY TABLE_SCHEMA, TABLE_NAME, ORDINAL_POSITION",
        [&](const Row &r) {
          const std::string sname = str(r, 0), tname = str(r, 1);
          if (Table *t = b.table(sname, tname)) {
            Column c;
            c.name = str(r, 2);
            c.type = str(r, 3);
            c.nullable = str(r, 4) == "YES";
            if (r[5]) c.default_value = *r[5];
            const std::string extra = lower(str(r, 6));
            c.auto_increment = extra.find("auto_increment") != std::string::npos;
            if (r[7] && !r[7]->empty()) c.comment = *r[7];
            if (r[8]) c.collation = *r[8];
            if (r[9] && !r[9]->empty()) c.generated = *r[9];
            t->columns.push_back(std::move(c));
            ++snap.columns;
          } else if (View *v = b.view(sname, tname)) {
            v->columns.push_back(str(r, 2));
          }
        });
    run(std::string("SELECT TABLE_SCHEMA, TABLE_NAME, INDEX_NAME, NON_UNIQUE, INDEX_TYPE, "
                    "COLUMN_NAME FROM information_schema.STATISTICS WHERE TABLE_SCHEMA") +
            k_not_performance + " ORDER BY TABLE_SCHEMA, TABLE_NAME, INDEX_NAME, SEQ_IN_INDEX",
        [&](const Row &r) {
          Table *t = b.table(str(r, 0), str(r, 1));
          if (t == nullptr) return;
          const std::string name = str(r, 2);
          if (t->indexes.empty() || t->indexes.back().name != (name == "PRIMARY" ? "" : name) ||
              (name == "PRIMARY") != (t->indexes.back().kind == "primary")) {
            Index ix;
            ix.name = name == "PRIMARY" ? "" : name;
            const std::string type = upper(str(r, 4));
            ix.kind = name == "PRIMARY"  ? "primary"
                      : type == "FULLTEXT" ? "fulltext"
                      : type == "SPATIAL"  ? "spatial"
                      : type == "VECTOR"   ? "vector"
                      : str(r, 3) == "0"   ? "unique"
                                           : "index";
            t->indexes.push_back(std::move(ix));
          }
          t->indexes.back().key_parts.emplace_back().column = str(r, 5);
        });
    run("SELECT k.TABLE_SCHEMA, k.TABLE_NAME, k.CONSTRAINT_NAME, k.COLUMN_NAME, "
        "k.REFERENCED_TABLE_SCHEMA, k.REFERENCED_TABLE_NAME, k.REFERENCED_COLUMN_NAME, "
        "r.UPDATE_RULE, r.DELETE_RULE FROM information_schema.KEY_COLUMN_USAGE k "
        "JOIN information_schema.REFERENTIAL_CONSTRAINTS r ON r.CONSTRAINT_SCHEMA = "
        "k.CONSTRAINT_SCHEMA AND r.CONSTRAINT_NAME = k.CONSTRAINT_NAME AND r.TABLE_NAME = "
        "k.TABLE_NAME WHERE k.REFERENCED_TABLE_NAME IS NOT NULL "
        "ORDER BY k.TABLE_SCHEMA, k.TABLE_NAME, k.CONSTRAINT_NAME, k.ORDINAL_POSITION",
        [&](const Row &r) {
          Table *t = b.table(str(r, 0), str(r, 1));
          if (t == nullptr) return;
          const std::string name = str(r, 2);
          if (t->foreign_keys.empty() || t->foreign_keys.back().name != name) {
            Foreign_key fk;
            fk.name = name;
            fk.ref_schema = str(r, 4) == str(r, 0) ? "" : str(r, 4);
            fk.ref_table = str(r, 5);
            fk.on_update = str(r, 7);
            fk.on_delete = str(r, 8);
            t->foreign_keys.push_back(std::move(fk));
          }
          t->foreign_keys.back().columns.push_back(str(r, 3));
          t->foreign_keys.back().ref_columns.push_back(str(r, 6));
        });
    run("SELECT TABLE_SCHEMA, TABLE_NAME, VIEW_DEFINITION FROM information_schema.VIEWS",
        [&](const Row &r) {
          if (View *v = b.view(str(r, 0), str(r, 1))) v->definition = str(r, 2);
        });
    std::map<std::tuple<std::string, std::string, std::string>, std::pair<size_t, size_t>> routines;
    run("SELECT ROUTINE_SCHEMA, ROUTINE_NAME, ROUTINE_TYPE, DTD_IDENTIFIER "
        "FROM information_schema.ROUTINES ORDER BY ROUTINE_SCHEMA, ROUTINE_NAME",
        [&](const Row &r) {
          const std::string sname = str(r, 0);
          Schema &sc = b.schema(sname);
          Routine rt;
          rt.name = str(r, 1);
          rt.kind = lower(str(r, 2));
          if (rt.kind == "function") rt.returns = str(r, 3);
          routines[{sname, rt.name, rt.kind}] = {b.schema_index[sname], sc.routines.size()};
          sc.routines.push_back(std::move(rt));
        });
    run("SELECT SPECIFIC_SCHEMA, SPECIFIC_NAME, ROUTINE_TYPE, ORDINAL_POSITION, PARAMETER_MODE, "
        "PARAMETER_NAME, DTD_IDENTIFIER FROM information_schema.PARAMETERS "
        "ORDER BY SPECIFIC_SCHEMA, SPECIFIC_NAME, ORDINAL_POSITION",
        [&](const Row &r) {
          const auto it = routines.find({str(r, 0), str(r, 1), lower(str(r, 2))});
          if (it == routines.end() || str(r, 3) == "0") return;  // 0: a function's result
          Routine &rt = b.schemas[it->second.first].routines[it->second.second];
          Parameter p;
          p.mode = rt.kind == "procedure" ? str(r, 4) : "";
          p.name = str(r, 5);
          p.type = str(r, 6);
          rt.parameters.push_back(std::move(p));
        });
    run("SELECT TRIGGER_SCHEMA, TRIGGER_NAME, ACTION_TIMING, EVENT_MANIPULATION, "
        "EVENT_OBJECT_TABLE FROM information_schema.TRIGGERS",
        [&](const Row &r) {
          Trigger tr;
          tr.name = str(r, 1);
          tr.timing = str(r, 2);
          tr.events = str(r, 3);
          tr.table = str(r, 4);
          b.schema(str(r, 0)).triggers.push_back(std::move(tr));
        });
    run("SELECT EVENT_SCHEMA, EVENT_NAME FROM information_schema.EVENTS", [&](const Row &r) {
      b.schema(str(r, 0)).events.emplace_back().name = str(r, 1);
    });
  } catch (const std::exception &e) {
    return fail(std::string("cannot read the catalog: ") + e.what());
  }
  for (const auto &sc : b.schemas) snap.tables += sc.tables.size();
  snap.catalog = std::make_shared<const Catalog>(Catalog::from_schemas(std::move(b.schemas)));
  snap.fetched = std::chrono::system_clock::now();
  return snap;
}

#else

std::optional<Live_snapshot> fetch_live_catalog(const Connection_uri &, std::string password,
                                                std::string *error, const Session_options &,
                                                bool *login_refused) {
  if (login_refused != nullptr) *login_refused = false;
  for (auto &c : password) c = 0;
  if (error != nullptr) *error = "this build has no MariaDB client library";
  return std::nullopt;
}

#endif

namespace {

// A name of a listing, as a stub of `s`, unless `s` has it already.
void add_listed(Schema &s, const Listed_names::Name &n) {
  if (n.type == "table") {
    if (s.table(n.name) != nullptr || s.view(n.name) != nullptr) return;
    Table t;
    t.name = n.name;
    t.stub = true;
    if (!n.comment.empty()) t.options.emplace_back("comment", n.comment);
    s.tables.push_back(std::move(t));
  } else if (n.type == "view") {
    if (s.view(n.name) != nullptr || s.table(n.name) != nullptr) return;
    View v;
    v.name = n.name;
    v.stub = true;
    s.views.push_back(std::move(v));
  } else if (n.type == "procedure" || n.type == "function") {
    if (s.routine(n.name, n.type) != nullptr) return;
    Routine r;
    r.name = n.name;
    r.kind = n.type;
    r.stub = true;
    s.routines.push_back(std::move(r));
  } else if (n.type == "trigger") {
    if (s.trigger(n.name) == nullptr) s.triggers.emplace_back().name = n.name;
  } else if (n.type == "event") {
    if (s.event(n.name) == nullptr) s.events.emplace_back().name = n.name;
  } else if (n.type == "sequence") {
    if (s.sequence(n.name) == nullptr) s.sequences.emplace_back().name = n.name;
  }
}

// Drops the objects of `type` ("" every type) of `s` that start with
// `prefix` and are not among `names` (lower-cased "type name"): a complete
// listing no longer lists them.
void drop_unlisted(Schema &s, const std::string &type, const std::string &prefix,
                   const std::set<std::string> &names) {
  const auto gone = [&](const char *t, const std::string &name) {
    return (type.empty() || type == t) && istarts_with(name, prefix) &&
           names.count(std::string(t) + " " + lower(name)) == 0;
  };
  std::erase_if(s.tables, [&](const Table &x) { return gone("table", x.name); });
  std::erase_if(s.views, [&](const View &x) { return gone("view", x.name); });
  std::erase_if(s.routines, [&](const Routine &x) { return gone(x.kind == "procedure" ? "procedure" : "function", x.name); });
  std::erase_if(s.triggers, [&](const Trigger &x) { return gone("trigger", x.name); });
  std::erase_if(s.events, [&](const Event &x) { return gone("event", x.name); });
  std::erase_if(s.sequences, [&](const Sequence &x) { return gone("sequence", x.name); });
}

}  // namespace

std::shared_ptr<const Catalog> apply_details(const Catalog &catalog,
                                             const Catalog_details &details) {
  std::vector<Schema> schemas = catalog.schemas();
  Listing schema_listing = catalog.schema_listing();
  // Pointers stay valid until the next schema is added or dropped.
  auto schema = [&](const std::string &name) -> Schema * {
    for (auto &s : schemas) {
      if (iequals(s.name, name)) return &s;
    }
    return nullptr;
  };
  auto schema_or_new = [&](const std::string &name) -> Schema & {
    if (Schema *s = schema(name)) return *s;
    Schema &s = schemas.emplace_back();
    s.name = name;
    s.declared = true;
    // Only what was read of it is known.
    s.listing.partial = true;
    return s;
  };
  for (const auto &l : details.listed) {
    if (l.type == "schema") {
      for (const auto &n : l.names) {
        if (schema(n.name) != nullptr) continue;
        Schema &s = schema_or_new(n.name);
        if (!n.comment.empty()) s.options.emplace_back("comment", n.comment);
      }
      if (l.complete) {
        std::erase_if(schemas, [&](const Schema &s) {
          return istarts_with(s.name, l.prefix) &&
                 std::none_of(l.names.begin(), l.names.end(),
                              [&](const Listed_names::Name &n) { return iequals(n.name, s.name); });
        });
        schema_listing.add("schema", l.prefix);
      }
      continue;
    }
    // A schema not known gets objects only when it has some.
    if (schema(l.schema) == nullptr && l.names.empty()) continue;
    Schema &s = schema_or_new(l.schema);
    for (const auto &n : l.names) add_listed(s, n);
    if (l.complete) {
      std::set<std::string> names;
      for (const auto &n : l.names) names.insert(n.type + " " + lower(n.name));
      drop_unlisted(s, l.type, l.prefix, names);
      s.listing.add(l.type, l.prefix);
    }
  }
  for (const auto &[sname, table] : details.tables) {
    Schema &s = schema_or_new(sname);
    Table *t = s.table(table.name);
    if (t == nullptr) {
      // Read by name: not listed before.
      std::erase_if(s.views, [&](const View &v) { return iequals(v.name, table.name); });
      t = &s.tables.emplace_back();
    }
    *t = table;
    t->stub = false;
  }
  for (const auto &[sname, view] : details.views) {
    Schema &s = schema_or_new(sname);
    auto it = std::find_if(s.views.begin(), s.views.end(), [&](const View &v) { return iequals(v.name, view.name); });
    if (it == s.views.end()) {
      std::erase_if(s.tables, [&](const Table &t) { return iequals(t.name, view.name); });
      it = s.views.insert(s.views.end(), View{});
    }
    *it = view;
    it->stub = false;
  }
  for (const auto &[sname, routine] : details.routines) {
    Schema *s = schema(sname);
    if (s == nullptr) continue;
    for (auto &r : s->routines) {
      if (iequals(r.name, routine.name) && iequals(r.kind, routine.kind)) {
        r = routine;
        r.stub = false;
      }
    }
  }
  // A table read in full lists its own foreign keys already.
  for (const auto &[sname, tname, fk] : details.incoming) {
    Schema *s = schema(sname);
    Table *t = s != nullptr ? s->table(tname) : nullptr;
    if (t == nullptr || !t->stub) continue;
    const bool known = std::any_of(t->foreign_keys.begin(), t->foreign_keys.end(), [&](const Foreign_key &k) {
      return k.name == fk.name && k.columns == fk.columns;
    });
    if (!known) t->foreign_keys.push_back(fk);
  }
  return std::make_shared<const Catalog>(Catalog::from_schemas(std::move(schemas), std::move(schema_listing)));
}

bool still_wanted(const Catalog &catalog, const Object_key &o) {
  const Schema *sc = catalog.find(o.schema);
  if (is_listing(o)) {
    if (listed_type(o) == "schema") return !catalog.schema_listing().covers("schema", o.name);
    return sc != nullptr ? !sc->listing.covers(listed_type(o), o.name)
                         : !catalog.schema_listing().covers("schema", o.schema);
  }
  if (sc == nullptr) return !catalog.schema_listing().covers("schema", o.schema);
  if (o.type == "table" || o.type == "view") {
    if (const Table *t = sc->table(o.name)) return t->stub;
    if (const View *v = sc->view(o.name)) return v->stub;
    // Not there: looked for until a listing says it is not.
    return !sc->listing.covers("table", o.name) || !sc->listing.covers("view", o.name);
  }
  const Routine *r = sc->routine(o.name, o.type);
  return r != nullptr && r->stub;
}

Live_catalog::Live_catalog(std::string uri, Live_catalog_options options,
                           std::function<void()> on_update)
    : m_uri(std::move(uri)),
      m_options(std::move(options)),
      m_on_update(std::move(on_update)),
      m_interval(m_options.refresh_interval),
      m_secrets(m_options.secrets) {
  m_normalized = normalize_connection_uri(m_uri).value_or("<invalid connection URI>");
  m_thread = std::thread([this] { run(); });
}

Live_catalog::~Live_catalog() {
  {
    std::lock_guard lock(m_mutex);
    m_stop = true;
  }
  m_cv.notify_all();
  m_thread.join();
  // Whoever still waits for details is let go.
  for (auto &r : m_detail_requests) r.done();
}

bool Live_catalog::request_details(const std::set<Object_key> &objects, std::function<void()> done) {
  if (!m_options.fetch_details || objects.empty()) return false;
  {
    std::lock_guard lock(m_mutex);
    if (m_stop) return false;
    m_detail_requests.push_back({std::vector<Object_key>(objects.begin(), objects.end()), std::move(done)});
  }
  m_cv.notify_all();
  return true;
}

bool Live_catalog::details(const std::set<Object_key> &objects, std::chrono::milliseconds wait) {
  auto done = std::make_shared<std::promise<void>>();
  auto future = done->get_future();
  if (!request_details(objects, [done] { done->set_value(); })) return false;
  return future.wait_for(wait) == std::future_status::ready;
}

void Live_catalog::use_schema(const std::string &schema) {
  if (schema.empty() || !m_options.fetch_details) return;
  std::set<Object_key> keys;
  {
    std::lock_guard lock(m_mutex);
    if (!m_in_use.insert(schema).second) return;
    add_use_keys(schema, keys);
  }
  request_details(keys, [] {});
}

void Live_catalog::add_use_keys(const std::string &schema, std::set<Object_key> &keys) const {
  keys.insert(listing_key(schema, "table", ""));
  keys.insert(listing_key(schema, "view", ""));
}

void Live_catalog::read_details(std::vector<Detail_request> requests) {
  // Each object once, and only those that did not fail.
  std::set<Object_key> wanted;
  {
    std::lock_guard lock(m_mutex);
    for (const auto &r : requests) {
      for (const auto &o : r.objects) {
        if (m_details_failed.count(o) == 0) wanted.insert(o);
      }
    }
  }
  fetch_details(wanted);
  for (auto &r : requests) r.done();
}

void Live_catalog::fetch_details(const std::set<Object_key> &asked) {
  // Only what the snapshot still lacks; nothing before the first reading
  // (the schemas in use are listed with it).
  std::set<Object_key> wanted = asked;
  const auto snap = snapshot();
  const Catalog *catalog = snap ? snap->catalog.get() : nullptr;
  if (catalog == nullptr) return;
  std::erase_if(wanted, [&](const Object_key &o) { return !still_wanted(*catalog, o); });
  if (wanted.empty()) return;
  std::string error;
  const auto details = m_options.fetch_details(
      m_uri, catalog, std::vector<Object_key>(wanted.begin(), wanted.end()), &error, [this] {
        std::lock_guard lock(m_mutex);
        return m_stop;
      });
  if (!details) {
    if (m_options.log) m_options.log("live catalog " + m_normalized + ": details: " + error);
    std::lock_guard lock(m_mutex);
    m_details_failed.insert(wanted.begin(), wanted.end());
    return;
  }
  // Into the snapshot of now: a reading may have replaced the one the
  // request saw.  The catalog is copied outside the lock, which requests
  // take for snapshot().
  std::shared_ptr<const Live_snapshot> base = snapshot();
  for (;;) {
    if (!base || !base->catalog) return;
    auto next = std::make_shared<Live_snapshot>(*base);
    next->catalog = apply_details(*base->catalog, *details);
    std::lock_guard lock(m_mutex);
    if (m_snapshot != base) {
      base = m_snapshot;
      continue;
    }
    m_snapshot = std::move(next);
    break;
  }
  std::lock_guard lock(m_mutex);
  const Catalog &now = *m_snapshot->catalog;
  // What the answer did not give (gone since, not there, more than a
  // page): not again.
  for (const auto &o : wanted) {
    if (still_wanted(now, o)) {
      m_details_failed.insert(o);
    } else {
      m_read.insert(o);
    }
  }
}

std::shared_ptr<const Catalog> Live_catalog::reread(std::shared_ptr<const Catalog> catalog,
                                                    const std::set<Object_key> &keys) {
  // Listings of all names first: what they list decides what else is
  // still wanted (a listing by prefix, a table by name).
  std::set<Object_key> first, then;
  for (const auto &k : keys) (is_listing(k) && k.name.empty() ? first : then).insert(k);
  for (const auto *stage : {&first, &then}) {
    std::set<Object_key> wanted;
    for (const auto &k : *stage) {
      if (still_wanted(*catalog, k)) wanted.insert(k);
    }
    if (wanted.empty()) continue;
    std::string error;
    const auto details = m_options.fetch_details(
        m_uri, catalog.get(), std::vector<Object_key>(wanted.begin(), wanted.end()), &error, [this] {
          std::lock_guard lock(m_mutex);
          return m_stop;
        });
    if (!details) {
      // Asked for again when a request wants it.
      if (m_options.log) m_options.log("live catalog " + m_normalized + ": reading again: " + error);
      continue;
    }
    catalog = apply_details(*catalog, *details);
    std::lock_guard lock(m_mutex);
    for (const auto &k : wanted) {
      if (!still_wanted(*catalog, k)) m_read.insert(k);
    }
  }
  return catalog;
}

void Live_catalog::refresh_schemas(const std::vector<std::string> &schemas, bool schema_list) {
  if (!m_options.fetch_details) return refresh();
  if (schemas.empty() && !schema_list) return;
  {
    std::lock_guard lock(m_mutex);
    if (!m_scope) m_scope.emplace();
    m_scope->schemas.insert(m_scope->schemas.end(), schemas.begin(), schemas.end());
    m_scope->schema_list = m_scope->schema_list || schema_list;
  }
  m_cv.notify_all();
}

void Live_catalog::reread_schemas(const Refresh_scope &scope) {
  const auto base = snapshot();
  if (!base || !base->catalog) return;
  const auto in_scope = [&](const std::string &schema) {
    return std::any_of(scope.schemas.begin(), scope.schemas.end(),
                       [&](const std::string &s) { return iequals(s, schema); });
  };
  const auto ours = [&](const Object_key &k) {
    return in_scope(k.schema) || (scope.schema_list && listed_type(k) == "schema");
  };
  std::set<Object_key> keys;
  {
    std::lock_guard lock(m_mutex);
    for (auto it = m_read.begin(); it != m_read.end();) {
      if (ours(*it)) {
        keys.insert(*it);
        it = m_read.erase(it);
      } else {
        ++it;
      }
    }
    std::erase_if(m_details_failed, ours);
    for (const auto &s : m_in_use) {
      if (in_scope(s)) add_use_keys(s, keys);
    }
  }
  if (scope.schema_list) keys.insert(listing_key("", "schema", ""));
  // What is read again is forgotten first.
  std::vector<Schema> schemas = base->catalog->schemas();
  for (auto &s : schemas) {
    if (!in_scope(s.name)) continue;
    Schema reset;
    reset.name = s.name;
    reset.declared = s.declared;
    reset.options = s.options;
    reset.listing.partial = true;
    s = std::move(reset);
  }
  Listing listing = base->catalog->schema_listing();
  if (scope.schema_list) listing = {true, {}};
  auto catalog = reread(std::make_shared<const Catalog>(Catalog::from_schemas(std::move(schemas), std::move(listing))),
                        keys);
  auto next = std::make_shared<Live_snapshot>(*base);
  next->catalog = std::move(catalog);
  next->fetched = std::chrono::system_clock::now();
  std::lock_guard lock(m_mutex);
  m_snapshot = std::move(next);
}

void Live_catalog::refresh() {
  {
    std::lock_guard lock(m_mutex);
    m_wanted = true;
  }
  m_cv.notify_all();
}

void Live_catalog::set_secrets(Secret_store_options secrets) {
  std::lock_guard lock(m_mutex);
  m_secrets = std::move(secrets);
}

void Live_catalog::set_refresh_interval(std::chrono::seconds interval) {
  {
    std::lock_guard lock(m_mutex);
    if (interval == m_interval) return;
    m_interval = interval;
    m_reschedule = true;
  }
  m_cv.notify_all();
}

std::shared_ptr<const Live_snapshot> Live_catalog::snapshot() const {
  std::lock_guard lock(m_mutex);
  return m_snapshot;
}

std::string Live_catalog::error() const {
  std::lock_guard lock(m_mutex);
  return m_error;
}

uint64_t Live_catalog::attempts() const {
  std::lock_guard lock(m_mutex);
  return m_attempts;
}

void Live_catalog::run() {
  using Clock = std::chrono::steady_clock;
  auto retry = m_options.retry_after;
  Clock::time_point next = Clock::time_point::max();
  // When the last attempt succeeded, nullopt after a failure; a new
  // interval counts from there.
  std::optional<Clock::time_point> last_success;
  // `from` + `interval`; never for 0, or one too long for the clock.
  const auto after = [](Clock::time_point from, std::chrono::seconds interval) {
    using std::chrono::duration_cast;
    if (interval.count() <= 0 ||
        interval > duration_cast<std::chrono::seconds>(Clock::time_point::max() - from)) {
      return Clock::time_point::max();
    }
    return from + interval;
  };
  // The password the server last refused, as a fingerprint (the password
  // itself is not kept), and the error it gave.
  std::optional<size_t> refused;
  std::string refused_error;
  bool asked = false;  // refresh() or the creation wanted this attempt
  // Attempts in a row that found no password: retried this often, then
  // only when asked (refresh(), which new secret-store settings call).
  constexpr unsigned k_unconfigured_retries = 3;
  unsigned unconfigured = 0;
  for (;;) {
    {
      std::unique_lock lock(m_mutex);
      for (;;) {
        // Also while requests or the fill keep the loop from waiting.
        if (m_reschedule) {
          m_reschedule = false;
          // After a failure the retry keeps its back-off.
          if (last_success) next = after(*last_success, m_interval);
        }
        if (m_stop || m_wanted || m_scope || !m_detail_requests.empty()) break;
        if (next == Clock::time_point::max()) {
          m_cv.wait(lock);
        } else if (m_cv.wait_until(lock, next) == std::cv_status::timeout) {
          break;
        }
      }
      if (m_stop) return;
      // The refresh interval or a retry's time came.  Waiting requests are
      // answered first.
      const bool due = m_detail_requests.empty() && next != Clock::time_point::max() &&
                       Clock::now() >= next;
      asked = m_wanted;
      if (asked) unconfigured = 0;
      if (!m_wanted && !due) {
        // Only some schemas are to be read again, or details were asked
        // for: the schedule stays as it is.  What a run changed comes
        // before the requests after it.
        if (m_scope) {
          const Refresh_scope scope = std::move(*m_scope);
          m_scope.reset();
          lock.unlock();
          reread_schemas(scope);
          if (m_on_update) m_on_update();
        } else {
          auto requests = std::move(m_detail_requests);
          m_detail_requests.clear();
          lock.unlock();
          read_details(std::move(requests));
        }
        continue;
      }
      m_wanted = false;
      // A reading reads again what any scope would.
      m_scope.reset();
    }
    next = Clock::time_point::max();

    std::string error;
    bool permanent = false;
    std::optional<Live_snapshot> snap;
    const auto parsed = parse_connection_uri(m_uri);
    if (!parsed) {
      error = "not a connection URI";
      permanent = true;
    } else if (m_options.fetch) {
      // Through the client (--mcp), SSH URIs too: the client's MariaDB
      // Shell opens the tunnel along with the session.
      if (m_options.log) m_options.log("live catalog " + m_normalized + ": reading through the client");
      snap = m_options.fetch(m_uri, &error, &permanent, [this] {
        std::lock_guard lock(m_mutex);
        return m_stop;
      });
    } else if (is_ssh_scheme(parsed->scheme)) {
      error = ssh_tunnel_refusal(parsed->scheme);
      permanent = true;
    } else if (!live_connections_supported()) {
      error = "this build has no MariaDB client library";
      permanent = true;
    } else if (parsed->password) {
      error = "a connection URI must not hold a password: store it with MariaDB Shell";
      permanent = true;
    } else {
      Secret_store_options secrets;
      {
        std::lock_guard lock(m_mutex);
        secrets = m_secrets;
      }
      const Secret_store store(secrets);
      const auto fingerprint = [](const std::string &p) { return std::hash<std::string>{}(p); };
      const auto connect = [&](const std::string &password, const std::string &source,
                               bool *login_refused) {
        if (m_options.log) {
          m_options.log("live catalog " + m_normalized + ": connecting" +
                        (source.empty() ? "" : " (password from " + source + ")"));
        }
        Session_options session = m_options.session;
        session.cancelled = [this] {
          std::lock_guard lock(m_mutex);
          return m_stop;
        };
        return fetch_live_catalog(*parsed, password, &error, session, login_refused);
      };
      std::string source;
      std::optional<std::string> password = store.password_for(m_uri, &source, &error);
      if (password) unconfigured = 0;
      if (!password) {
        // Tried again with back-off a few times: the user may store one
        // meanwhile.
        error = "connection not configured: " + error;
        permanent = ++unconfigured > k_unconfigured_retries;
      } else if (refused && !asked && fingerprint(*password) == *refused) {
        error = refused_error;
        wipe(*password);
      } else {
        bool login_refused = false;
        snap = connect(*password, source, &login_refused);
        if (!snap && login_refused) {
          // The password may have changed in the store since it was read.
          std::string fresh_source, ignored;
          auto fresh = store.password_for(m_uri, &fresh_source, &ignored);
          if (fresh && *fresh != *password) {
            if (m_options.log) {
              m_options.log("live catalog " + m_normalized + ": the secret store has a new password");
            }
            password.swap(fresh);
            snap = connect(*password, fresh_source, &login_refused);
          }
          if (fresh) wipe(*fresh);
        }
        if (!snap && login_refused) {
          error += " (the stored password was refused: store the new one with MariaDB Shell)";
          refused = fingerprint(*password);
          refused_error = error;
        } else {
          refused.reset();
        }
        wipe(*password);
      }
    }
    if (snap && snap->catalog && m_options.fetch_details) {
      // What was read since the last reading, and the schemas in use, read
      // again before the snapshot goes out.
      std::set<Object_key> keys;
      {
        std::lock_guard lock(m_mutex);
        keys.swap(m_read);
        m_details_failed.clear();
        for (const auto &s : m_in_use) add_use_keys(s, keys);
      }
      snap->catalog = reread(snap->catalog, keys);
    }
    {
      std::lock_guard lock(m_mutex);
      ++m_attempts;
      if (snap) {
        m_snapshot = std::make_shared<const Live_snapshot>(std::move(*snap));
        m_error.clear();
        last_success = Clock::now();
        next = after(*last_success, m_interval);
      } else {
        last_success.reset();
        m_error = error;
      }
    }
    if (m_options.log) {
      if (snap) {
        const auto s = snapshot();
        m_options.log("live catalog " + m_normalized + ": " + std::to_string(s->tables) +
                      " tables, " + std::to_string(s->columns) + " columns, server " +
                      s->server.version);
      } else {
        m_options.log("live catalog " + m_normalized + ": " + error);
      }
    }
    if (snap) {
      retry = m_options.retry_after;
    } else if (!permanent) {
      next = Clock::now() + retry;
      retry = std::min<std::chrono::milliseconds>(retry * 2, std::chrono::minutes(5));
    }
    if (m_on_update) m_on_update();
  }
}

}  // namespace mdbls
