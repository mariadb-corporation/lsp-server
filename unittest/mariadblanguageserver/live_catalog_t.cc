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

// Details on demand: a live catalog whose reading leaves stubs, and the
// details read on its own thread when a request asks.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

#include "mdbls/live_catalog.h"

namespace mdbls {

namespace {

using namespace std::chrono_literals;

// A reading with one schema of two stub tables.
std::optional<Live_snapshot> stub_reading(const std::string &, std::string *, bool *,
                                          const std::function<bool()> &) {
  Schema s;
  s.name = "shop";
  for (const char *name : {"customer", "orders"}) {
    Table t;
    t.name = name;
    t.stub = true;
    s.tables.push_back(t);
  }
  Live_snapshot snap;
  snap.catalog = std::make_shared<const Catalog>(Catalog::from_schemas({s}));
  return snap;
}

// The details of a table: one column named after it.
Catalog_details table_details(const std::vector<Object_key> &objects) {
  Catalog_details d;
  for (const auto &o : objects) {
    Table t;
    t.name = o.name;
    Column c;
    c.name = o.name + "_id";
    t.columns.push_back(c);
    d.tables.emplace_back(o.schema, t);
  }
  return d;
}

std::shared_ptr<const Live_snapshot> first_snapshot(const Live_catalog &lc) {
  for (int i = 0; i < 500 && !lc.snapshot(); ++i) std::this_thread::sleep_for(10ms);
  return lc.snapshot();
}

const Table *table(const std::shared_ptr<const Live_snapshot> &snap, const char *name) {
  const Schema *s = snap->catalog->find("shop");
  return s != nullptr ? s->table(name) : nullptr;
}

}  // namespace

// Through the client, an SSH URI is read as any other: the client's
// shell opens the tunnel.
TEST(Live_catalog, an_ssh_uri_is_read_through_the_client) {
  const std::string uri = "mariadb+ssh://root@db.internal?ssh-host=bastion";
  std::string asked;
  Live_catalog_options o;
  o.fetch = [&](const std::string &u, std::string *error, bool *permanent,
                const std::function<bool()> &cancelled) {
    asked = u;
    return stub_reading(u, error, permanent, cancelled);
  };
  Live_catalog lc(uri, o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_EQ(lc.error(), "");
  // As given, not normalized: the ssh-* options are the client's to read.
  EXPECT_EQ(asked, uri);
}

TEST(Live_catalog_details, read_once_when_asked) {
  std::atomic<int> fetches{0};
  std::vector<Object_key> asked;
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects, std::string *,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    ++fetches;
    asked = objects;
    return table_details(objects);
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_TRUE(table(lc.snapshot(), "customer")->stub);

  EXPECT_TRUE(lc.details({{"shop", "customer", "table"}}, 5s));
  EXPECT_EQ(fetches, 1);
  EXPECT_EQ(asked, (std::vector<Object_key>{{"shop", "customer", "table"}}));
  const Table *customer = table(lc.snapshot(), "customer");
  EXPECT_FALSE(customer->stub);
  ASSERT_EQ(customer->columns.size(), 1u);
  EXPECT_EQ(customer->columns[0].name, "customer_id");
  EXPECT_TRUE(table(lc.snapshot(), "orders")->stub);

  // Read already: not asked for again.
  EXPECT_TRUE(lc.details({{"shop", "customer", "table"}}, 5s));
  EXPECT_EQ(fetches, 1);
}

TEST(Live_catalog_details, a_failure_is_not_asked_for_again) {
  std::atomic<int> fetches{0};
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &, std::string *error,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    ++fetches;
    *error = "gone";
    return std::nullopt;
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_TRUE(table(lc.snapshot(), "orders")->stub);
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_EQ(fetches, 1);
  // A reading of the catalog forgets the failure.
  lc.refresh();
  for (int i = 0; i < 500 && lc.attempts() < 2; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_EQ(fetches, 2);
}

TEST(Live_catalog_details, a_schema_to_fill_is_read_in_the_background) {
  std::mutex mutex;
  std::vector<std::vector<Object_key>> asked;
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects, std::string *,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    {
      std::lock_guard lock(mutex);
      asked.push_back(objects);
    }
    auto d = table_details(objects);
    d.fill.push_back("shop");
    return d;
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_TRUE(lc.details({{"shop", "customer", "table"}}, 5s));
  // orders follows without being asked for, once.
  for (int i = 0; i < 500 && table(lc.snapshot(), "orders")->stub; ++i) std::this_thread::sleep_for(10ms);
  EXPECT_FALSE(table(lc.snapshot(), "orders")->stub);
  std::this_thread::sleep_for(50ms);
  std::lock_guard lock(mutex);
  EXPECT_EQ(asked, (std::vector<std::vector<Object_key>>{{{"shop", "customer", "table"}},
                                                         {{"shop", "orders", "table"}}}));
}

TEST(Live_catalog_details, a_failed_fill_does_not_keep_a_request_from_asking) {
  std::mutex mutex;
  std::vector<std::vector<Object_key>> asked;
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects,
                        std::string *error, const std::function<bool()> &) -> std::optional<Catalog_details> {
    size_t n;
    {
      std::lock_guard lock(mutex);
      asked.push_back(objects);
      n = asked.size();
    }
    // The background batch (the second call) fails.
    if (n == 2) {
      *error = "timed out";
      return std::nullopt;
    }
    auto d = table_details(objects);
    d.fill.push_back("shop");
    return d;
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_TRUE(lc.details({{"shop", "customer", "table"}}, 5s));
  for (int i = 0; i < 500; ++i) {
    {
      std::lock_guard lock(mutex);
      if (asked.size() >= 2) break;
    }
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_FALSE(table(lc.snapshot(), "orders")->stub);
}

TEST(Live_catalog_details, what_the_fetcher_did_not_describe_is_not_asked_for_again) {
  std::atomic<int> fetches{0};
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &, std::string *,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    ++fetches;
    return Catalog_details{};  // dropped since the reading
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_TRUE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_EQ(fetches, 1);
}

TEST(Live_catalog_details, slow_details_arrive_after_the_wait) {
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects, std::string *,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    std::this_thread::sleep_for(300ms);
    return table_details(objects);
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  EXPECT_FALSE(lc.details({{"shop", "orders", "table"}}, 20ms));
  for (int i = 0; i < 200 && table(lc.snapshot(), "orders")->stub; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_FALSE(table(lc.snapshot(), "orders")->stub);
}

TEST(Live_catalog_details, a_request_is_called_back_when_they_are_in) {
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects, std::string *,
                        const std::function<bool()> &) -> std::optional<Catalog_details> {
    std::this_thread::sleep_for(50ms);
    return table_details(objects);
  };
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  auto done = std::make_shared<std::promise<void>>();
  ASSERT_TRUE(lc.request_details({{"shop", "orders", "table"}}, [done] { done->set_value(); }));
  ASSERT_EQ(done->get_future().wait_for(5s), std::future_status::ready);
  EXPECT_FALSE(table(lc.snapshot(), "orders")->stub);
  // Nothing to ask for: refused, never called back.
  EXPECT_FALSE(lc.request_details({}, [] { ADD_FAILURE(); }));
}

TEST(Live_catalog_details, nothing_to_wait_for_without_a_fetcher) {
  Live_catalog_options o;
  o.fetch = stub_reading;
  Live_catalog lc("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(lc));
  const auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(lc.details({{"shop", "orders", "table"}}, 5s));
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
}

TEST(Live_catalog_details, shutting_down_lets_a_waiting_request_go) {
  std::atomic<bool> entered{false};
  Live_catalog_options o;
  o.fetch = stub_reading;
  o.fetch_details = [&](const std::string &, const Catalog *, const std::vector<Object_key> &objects, std::string *,
                        const std::function<bool()> &cancelled) -> std::optional<Catalog_details> {
    entered = true;
    while (!cancelled()) std::this_thread::sleep_for(5ms);
    return table_details(objects);
  };
  auto lc = std::make_unique<Live_catalog>("mariadb://u@h:1", o);
  ASSERT_TRUE(first_snapshot(*lc));
  std::thread waiter([&] { lc->details({{"shop", "orders", "table"}}, 10s); });
  for (int i = 0; i < 500 && !entered; ++i) std::this_thread::sleep_for(5ms);
  const auto started = std::chrono::steady_clock::now();
  lc.reset();
  waiter.join();
  EXPECT_LT(std::chrono::steady_clock::now() - started, 5s);
}

}  // namespace mdbls
