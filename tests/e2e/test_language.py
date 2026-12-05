# Copyright (c) 2026, MariaDB plc.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is distributed in the hope that it will be useful,  but
# WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See
# the GNU General Public License, version 2.0, for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software Foundation, Inc.,
# 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA

"""End-to-end tests of completion, hover, navigation, rename, signature help,
workspace symbols and the workspace catalog (P5), over LSP."""

import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(__file__))
from lsp_client import Client, Lsp_error, Request_error  # noqa: E402
import sandbox  # noqa: E402
from test_lsp import BINARY, URI, Lsp_test  # noqa: E402

SCHEMA = """CREATE DATABASE shop;
USE shop;
CREATE TABLE customer (id INT PRIMARY KEY, name VARCHAR(80) NOT NULL COMMENT 'full name',
  email VARCHAR(120));
CREATE TABLE orders (id INT PRIMARY KEY, customer_id INT, total DECIMAL(10,2),
  FOREIGN KEY (customer_id) REFERENCES customer (id));
CREATE FUNCTION order_count(c INT) RETURNS INT RETURN 1;
"""


def position_of(text, needle, offset=0):
    at = text.index(needle) + offset
    before = text[:at]
    return {"line": before.count("\n"), "character": len(before) - (before.rfind("\n") + 1)}


def split_cursor(text):
    """`text` without its '|', and the LSP position of the '|'."""
    at = text.index("|")
    return text[:at] + text[at + 1:], position_of(text, "|")


def range_text(text, r):
    lines = text.split("\n")
    s, e = r["start"], r["end"]
    if s["line"] == e["line"]:
        return lines[s["line"]][s["character"]:e["character"]]
    return None


class Language_test(Lsp_test):
    def open_at(self, sql, options=None, capabilities=None):
        """Opens SCHEMA + sql; returns (text, position of the |)."""
        c = self.client
        c.initialize(options, capabilities)
        text, pos = split_cursor(SCHEMA + sql)
        c.open(URI, text)
        return text, pos

    def at(self, method, pos, **params):
        return self.client.request(method, {"textDocument": {"uri": URI}, "position": pos,
                                            **params})


class Completion(Language_test):
    def test_columns_of_an_alias(self):
        text, pos = self.open_at("SELECT c.| FROM customer c;")
        r = self.at("textDocument/completion", pos)
        labels = sorted(i["label"] for i in r["items"])
        self.assertEqual(labels, ["email", "id", "name"])
        name = next(i for i in r["items"] if i["label"] == "name")
        self.assertEqual(name["kind"], 5)
        self.assertEqual(name["detail"], "VARCHAR(80) NOT NULL")
        self.assertEqual(name["textEdit"]["range"]["start"], pos)

    def test_tables_with_a_prefix_and_its_range(self):
        text, pos = self.open_at("SELECT * FROM cu|")
        r = self.at("textDocument/completion", pos)
        self.assertEqual([i["label"] for i in r["items"]], ["customer"])
        edit = r["items"][0]["textEdit"]
        self.assertEqual(range_text(text, edit["range"]), "cu")
        self.assertEqual(edit["newText"], "customer")

    def test_keywords_and_functions(self):
        text, pos = self.open_at("SELECT * FROM orders WHERE total |")
        labels = [i["label"] for i in self.at("textDocument/completion", pos)["items"]]
        for k in ("BETWEEN", "IN", "IS", "LIKE"):
            self.assertIn(k, labels)
        self.client.change(URI, 2, [{"text": text.replace("WHERE total ", "WHERE coal")}])
        text2 = text.replace("WHERE total ", "WHERE coal")
        r = self.at("textDocument/completion", position_of(text2, "WHERE coal", 10))
        coalesce = next(i for i in r["items"] if i["label"] == "COALESCE")
        self.assertEqual(coalesce["kind"], 3)
        self.assertIn("COALESCE(value,...)", coalesce["documentation"]["value"])

    def test_snippets_when_the_client_takes_them(self):
        caps = {"textDocument": {"completion": {"completionItem": {"snippetSupport": True}}}}
        text, pos = self.open_at("SELECT order_c|", capabilities=caps)
        item = next(i for i in self.at("textDocument/completion", pos)["items"]
                    if i["label"] == "order_count")
        self.assertEqual(item["textEdit"]["newText"], "order_count($0)")
        self.assertEqual(item["insertTextFormat"], 2)

    def test_a_column_brings_its_table_and_a_table_asks_again(self):
        # shop is the current schema (USE shop): its tables first, then on.
        text, pos = self.open_at("SELECT |;")
        r = self.at("textDocument/completion", pos)
        customer = next(i for i in r["items"] if i["label"] == "customer")
        self.assertEqual(customer["textEdit"]["newText"], "customer.")
        self.assertEqual(customer["command"]["command"], "editor.action.triggerSuggest")

        self.client.change(URI, 2, [{"text": text.replace("SELECT ;", "SELECT customer.;")}])
        text2 = text.replace("SELECT ;", "SELECT customer.;")
        r = self.at("textDocument/completion", position_of(text2, "customer.;", 9))
        name = next(i for i in r["items"] if i["label"] == "name")
        edits = name["additionalTextEdits"]
        self.assertEqual([range_text(text2, e["range"]) for e in edits], ["customer.", ""])
        self.assertEqual([e["newText"] for e in edits], ["c.", "\n  FROM customer AS c"])
        self.assertNotIn("command", name)

        # A second table: joined on its foreign key.
        text3 = text.replace("SELECT ;", "SELECT c.name, orders. FROM customer AS c;")
        self.client.change(URI, 3, [{"text": text3}])
        r = self.at("textDocument/completion", position_of(text3, "orders. FROM", 7))
        total = next(i for i in r["items"] if i["label"] == "total")
        self.assertEqual([e["newText"] for e in total["additionalTextEdits"]],
                         ["o.", "\n  LEFT OUTER JOIN orders AS o ON o.customer_id = c.id"])

    def test_without_a_line_width_the_join_stays_on_the_line(self):
        # No limit: the join stays on the line.
        text, pos = self.open_at("SELECT c.name, orders.| FROM customer AS c;", {"lineWidth": 0})
        total = next(i for i in self.at("textDocument/completion", pos)["items"] if i["label"] == "total")
        self.assertEqual(total["additionalTextEdits"][-1]["newText"],
                         " LEFT OUTER JOIN orders AS o ON o.customer_id = c.id")
        self.assertNotIn("insertTextMode", total)

    def test_a_snippet_with_a_line_break_is_inserted_as_is(self):
        # A FROM in the item's own text, on a line of its own.
        caps = {"textDocument": {"completion": {"completionItem": {"snippetSupport": True}}}}
        text, pos = self.open_at("SELECT 1,\n  customer.|;", capabilities=caps)
        name = next(i for i in self.at("textDocument/completion", pos)["items"] if i["label"] == "name")
        self.assertEqual(name["textEdit"]["newText"], "name$0\n  FROM customer AS c")
        self.assertEqual(name["insertTextMode"], 1)

    def test_the_clause_and_table_settings(self):
        text, pos = self.open_at("SELECT customer.|;", {"indentClauses": False})
        name = next(i for i in self.at("textDocument/completion", pos)["items"] if i["label"] == "name")
        self.assertEqual(name["additionalTextEdits"][-1]["newText"], "\nFROM customer AS c")
        self.client.notify("workspace/didChangeConfiguration",
                           {"settings": {"mariadb": {"completionAddsTables": False}}})
        name = next(i for i in self.at("textDocument/completion", pos)["items"] if i["label"] == "name")
        self.assertNotIn("additionalTextEdits", name)

    def test_lower_case_keywords(self):
        text, pos = self.open_at("sel|", {"keywordCase": "lower"})
        labels = [i["label"] for i in self.at("textDocument/completion", pos)["items"]]
        self.assertIn("select", labels)


class Formatting(Lsp_test):
    QUERY = ("select o.id, c.name from orders o join customer c on c.id = o.customer_id "
             "where o.total > 100 and c.name like 'A%';\n")

    def format(self, method, text, options=None, **params):
        result = self.client.initialize(options)
        caps = result["capabilities"]
        self.assertTrue(caps["documentFormattingProvider"])
        self.assertTrue(caps["documentRangeFormattingProvider"])
        self.client.open(URI, text)
        return self.client.request(method, {"textDocument": {"uri": URI},
                                            "options": {"tabSize": 4, "insertSpaces": True},
                                            **params})

    def test_a_document_gets_its_queries_laid_out(self):
        text = "DROP TABLE t;\nCREATE TABLE t (id INT, name TEXT);\n" + self.QUERY
        edits = self.format("textDocument/formatting", text)
        self.assertEqual(len(edits), 2)
        # tabSize 4: the columns, the clauses, and the join under FROM, one
        # level of four spaces deeper.
        self.assertEqual(edits[0]["range"]["start"], {"line": 1, "character": 0})
        self.assertEqual(edits[0]["newText"], "CREATE TABLE t (\n    id INT,\n    name TEXT\n)")
        self.assertEqual(edits[1]["range"]["start"], {"line": 2, "character": 0})
        self.assertEqual(edits[1]["newText"],
                         "SELECT o.id, c.name\n"
                         "    FROM orders o\n"
                         "        JOIN customer c ON c.id = o.customer_id\n"
                         "    WHERE o.total > 100 AND c.name LIKE 'A%'")
        # Without indentClauses, the clauses at the statement's level.
        self.client.notify("workspace/didChangeConfiguration",
                           {"settings": {"mariadb": {"indentClauses": False}}})
        edits = self.client.request("textDocument/formatting", {
            "textDocument": {"uri": URI}, "options": {"tabSize": 4, "insertSpaces": True}})
        self.assertEqual(edits[1]["newText"],
                         "SELECT o.id, c.name\n"
                         "FROM orders o\n"
                         "    JOIN customer c ON c.id = o.customer_id\n"
                         "WHERE o.total > 100 AND c.name LIKE 'A%'")

    def test_a_range_formats_the_statements_it_touches(self):
        text = "select 1;\n" + self.QUERY

        def line(n):
            return {"start": {"line": n, "character": 0}, "end": {"line": n, "character": 3}}

        edits = self.format("textDocument/rangeFormatting", text, {"lineWidth": 0}, range=line(1))
        self.assertEqual([e["newText"] for e in edits],
                         ["SELECT o.id, c.name FROM orders o JOIN customer c ON c.id = o.customer_id "
                          "WHERE o.total > 100 AND c.name LIKE 'A%'"])
        edits = self.client.request("textDocument/rangeFormatting", {
            "textDocument": {"uri": URI}, "options": {"tabSize": 2, "insertSpaces": True}, "range": line(0)})
        self.assertEqual([e["newText"] for e in edits], ["SELECT 1"])


    def test_the_indentation_setting_wins_over_the_editor_s(self):
        text = self.QUERY
        joined = "JOIN customer c ON c.id = o.customer_id\n"
        edits = self.format("textDocument/formatting", text, {"indentation": "tab"})
        self.assertIn("\n\t\t" + joined, edits[0]["newText"])
        c = self.client
        for setting, unit in (("2 spaces", "  "), ("4 spaces", "    "), ("editor", "    ")):
            c.notify("workspace/didChangeConfiguration",
                     {"settings": {"mariadb": {"indentation": setting}}})
            # The editor's tabSize is 2 here: "editor" follows it.
            edits = c.request("textDocument/formatting", {
                "textDocument": {"uri": URI},
                "options": {"tabSize": 2 if setting == "editor" else 8, "insertSpaces": True}})
            want = "  " if setting == "editor" else unit
            self.assertIn("\n" + want * 2 + joined, edits[0]["newText"], setting)

    def test_cli_indent(self):
        self.client.initialize()  # shut down by tearDown
        with tempfile.NamedTemporaryFile("w", suffix=".sql", delete=False) as f:
            f.write(self.QUERY)
        try:
            for arg, unit in (("tab", "\t"), ("4", "    "), ("2", "  ")):
                r = subprocess.run([BINARY, "format", "--indent", arg, f.name],
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("\n" + unit * 2 + "JOIN customer c", r.stdout)
            r = subprocess.run([BINARY, "format", "--no-indent-clauses", f.name],
                               capture_output=True, text=True)
            self.assertIn("\nFROM orders o\n  JOIN customer c", r.stdout)
            r = subprocess.run([BINARY, "format", "--indent", "3", f.name], capture_output=True,
                               text=True)
            self.assertEqual(r.returncode, 2)
        finally:
            os.unlink(f.name)


class Navigation(Language_test):
    def test_hover(self):
        text, pos = self.open_at("SELECT o.total, c.na|me FROM orders o JOIN customer c "
                                 "ON c.id = o.customer_id;")
        h = self.at("textDocument/hover", pos)
        self.assertIn("**column** `customer`.`name`", h["contents"]["value"])
        self.assertIn("full name", h["contents"]["value"])
        self.assertEqual(range_text(text, h["range"]), "name")
        self.assertIsNone(self.at("textDocument/hover", position_of(text, "SELECT", 2)))

    def test_definition_in_the_document(self):
        text, pos = self.open_at("SELECT * FROM ord|ers;")
        locs = self.at("textDocument/definition", pos)
        self.assertEqual(len(locs), 1)
        self.assertEqual(locs[0]["uri"], URI)
        self.assertEqual(locs[0]["range"]["start"], position_of(text, "orders ("))
        # An alias goes to where it is defined.
        text2 = text.replace("SELECT * FROM orders;", "SELECT x.id FROM orders x;")
        self.client.change(URI, 2, [{"text": text2}])
        locs = self.at("textDocument/definition", position_of(text2, "x.id"))
        self.assertEqual(locs[0]["range"]["start"], position_of(text2, "x;"))

    def test_references_and_highlight(self):
        text, pos = self.open_at("SELECT c.name FROM customer c WHERE c.id > 0;\n"
                                 "UPDATE customer SET na|me = 'x';\n")
        refs = self.at("textDocument/references", pos, context={"includeDeclaration": True})
        self.assertEqual([range_text(text, r["range"]) for r in refs], ["name"] * 3)
        refs = self.at("textDocument/references", pos, context={"includeDeclaration": False})
        self.assertEqual(len(refs), 2)
        hl = self.at("textDocument/documentHighlight", position_of(text, "c WHERE"))
        self.assertEqual(len(hl), 3)  # c.name, the alias, c.id
        self.assertEqual(sorted(h["kind"] for h in hl), [2, 2, 3])

    def test_rename(self):
        text, pos = self.open_at("SELECT c|.name FROM customer c WHERE c.id > 0;")
        prep = self.at("textDocument/prepareRename", pos)
        self.assertEqual(prep["placeholder"], "c")
        edit = self.at("textDocument/rename", pos, newName="cust")
        edits = edit["changes"][URI]
        self.assertEqual(len(edits), 3)
        self.assertTrue(all(e["newText"] == "cust" for e in edits))
        # A table the document defines, everywhere; a reserved word is quoted.
        edit = self.at("textDocument/rename", position_of(text, "customer c"), newName="order")
        edits = edit["changes"][URI]
        self.assertEqual(len(edits), 3)  # CREATE TABLE, REFERENCES, FROM
        self.assertTrue(all(e["newText"] == "`order`" for e in edits))
        # A built-in function cannot be renamed.
        text2 = text + "\nSELECT NOW();"
        self.client.change(URI, 2, [{"text": text2}])
        with self.assertRaises(Lsp_error):
            self.at("textDocument/prepareRename", position_of(text2, "NOW", 1))

    def test_signature_help(self):
        text, pos = self.open_at("SELECT SUBSTRING(name, 2, |) FROM customer;")
        h = self.at("textDocument/signatureHelp", pos)
        self.assertEqual(h["activeParameter"], 2)
        sig = h["signatures"][h["activeSignature"]]
        self.assertEqual(sig["label"], "SUBSTRING(str,pos,len)")
        b, e = sig["parameters"][2]["label"]
        self.assertEqual(sig["label"][b:e], "len")
        text2 = text.replace("SUBSTRING(name, 2, )", "order_count(")
        self.client.change(URI, 2, [{"text": text2}])
        h = self.at("textDocument/signatureHelp", position_of(text2, "order_count(", 12))
        self.assertEqual(h["signatures"][0]["label"], "order_count(c INT) RETURNS INT")


class Workspace(unittest.TestCase):
    """catalogFiles: names defined in other files, in the order given."""

    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp(prefix="mdbls-ws-"))
        (self.dir / "db").mkdir()
        (self.dir / "db" / "01_schema.sql").write_text(
            "CREATE DATABASE app;\nUSE app;\nCREATE TABLE account (id INT, login VARCHAR(40));\n")
        (self.dir / "db" / "02_more.sql").write_text(
            "ALTER TABLE account ADD COLUMN created DATETIME;\n"
            "CREATE VIEW active AS SELECT id FROM account;\n")
        self.client = Client(BINARY)

    def tearDown(self):
        self.assertEqual(self.client.close(), 0)
        shutil.rmtree(self.dir, ignore_errors=True)

    def initialize(self):
        self.client.initialize({"catalogFiles": ["db"]}, root_uri=self.dir.as_uri())

    def complete_until(self, text, pos, label, timeout=20):
        """The workspace catalog is read in the background."""
        return labels_when_read(self.client, pos, label, timeout)

    def test_names_from_catalog_files(self):
        self.initialize()
        text, pos = split_cursor("USE app;\nSELECT a.| FROM account a;\n")
        self.client.open(URI, text)
        labels = self.complete_until(text, pos, "created")
        self.assertEqual(sorted(labels), ["created", "id", "login"])
        locs = self.client.request("textDocument/definition", {
            "textDocument": {"uri": URI}, "position": position_of(text, "account a")})
        self.assertEqual(len(locs), 1)
        self.assertTrue(locs[0]["uri"].endswith("/db/01_schema.sql"))
        self.assertEqual(locs[0]["range"]["start"], {"line": 2, "character": 13})
        h = self.client.request("textDocument/hover", {
            "textDocument": {"uri": URI}, "position": position_of(text, "account a")})
        self.assertIn("Defined in the workspace.", h["contents"]["value"])

    def test_workspace_symbols(self):
        self.initialize()
        self.client.open(URI, "CREATE TABLE local_thing (a INT);\n")
        deadline = time.monotonic() + 20
        while True:
            syms = self.client.request("workspace/symbol", {"query": "acc"})
            if syms or time.monotonic() > deadline:
                break
            time.sleep(0.1)
        self.assertEqual([s["name"] for s in syms], ["account"])
        self.assertEqual(syms[0]["containerName"], "app")
        self.assertTrue(syms[0]["location"]["uri"].endswith("01_schema.sql"))
        syms = self.client.request("workspace/symbol", {"query": "local"})
        self.assertEqual([(s["name"], s["location"]["uri"]) for s in syms],
                         [("local_thing", URI)])


def generated_document(size):
    """SCHEMA, then queries of all kinds until `size` bytes."""
    parts = [SCHEMA]
    n = 0
    total = len(SCHEMA)
    while total < size:
        chunk = (
            "SELECT c.name, o.total FROM customer c JOIN orders o ON o.customer_id = c.id "
            "WHERE o.total > %d ORDER BY c.name;\n"
            "INSERT INTO orders (id, customer_id, total) VALUES (%d, %d, %d.50);\n"
            "UPDATE customer SET email = 'x%d@example.com' WHERE id = %d;\n" % (n, n, n, n, n, n))
        parts.append(chunk)
        total += len(chunk)
        n += 1
    return "".join(parts)


class Performance(Language_test):
    """P5's target: completion at a 1 MB document, p95 under 20 ms (release
    builds; MDBLS_COMPLETION_P95_MS sets the bound)."""

    def test_completion_latency_at_1_mb(self):
        c = self.client
        c.initialize()
        text = generated_document(1 << 20)
        c.open(URI, text)
        lines = text.split("\n")
        # Cursor positions spread over the document: after "o." in a
        # SELECT, after "FROM ", in a WHERE.
        positions = []
        for k in range(60):
            line = 8 + (len(lines) - 10) * k // 60
            while "SELECT c.name" not in lines[line]:
                line += 1
            l = lines[line]
            # ... and one letter into a word, where keywords are probed.
            for col in (l.index("o.total") + 2, l.index("FROM ") + 5, l.index("WHERE ") + 6,
                        l.index("WHERE ") + 7, l.index("ORDER BY ") + 10):
                positions.append({"line": line, "character": col})
        self.at("textDocument/completion", positions[0])  # the outline is built once
        times = []
        for p in positions:
            t0 = time.perf_counter()
            r = self.at("textDocument/completion", p)
            times.append((time.perf_counter() - t0) * 1000)
            self.assertTrue(r["items"])
        times.sort()
        p95 = times[int(len(times) * 0.95) - 1]
        bound = float(os.environ.get("MDBLS_COMPLETION_P95_MS", "100"))
        print("\ncompletion at %d bytes: median %.2f ms, p95 %.2f ms, max %.2f ms (bound %g)" %
              (len(text), times[len(times) // 2], p95, times[-1], bound), file=sys.stderr)
        self.assertLess(p95, bound)


# What the MCP plugin's db.* tools answer for a server with one schema,
# `store`, as the extension hands them on through mariadb/dbCall.
MCP_ANSWERS = {
    ("db.execute_sql",): {"result_sets": [{"columns": ["sql_mode", "version", "schema_name"],
                                           "rows": [{"sql_mode": "ANSI_QUOTES",
                                                     "version": "11.8.3-MariaDB",
                                                     "schema_name": None}]}]},
    ("db.list_schemas",): [{"schema_name": "store", "schema_type": "User Schema",
                            "schema_comment": ""}],
    ("db.list_objects", "store", "table"): [{"name": "item", "comment": ""},
                                            {"name": "sale", "comment": ""}],
    ("db.list_objects", "store", "view"): [{"name": "cheap", "comment": "VIEW"}],
    ("db.list_objects", "store", "procedure"): [{"name": "restock"}],
    ("db.list_objects", "store", "function"): [],
    ("db.list_objects", "store", "trigger"): [],
    ("db.list_objects", "store", "event"): [],
    ("db.list_objects", "store", "sequence"): [],
    ("db.get_object_details", "store", "item", "table"): {
        "basic": {"schema": "store", "name": "item", "type": "table", "comment": ""},
        "columns": [
            {"name": "id", "datatype": "int(11)", "not_null": 1, "is_primary": 1, "is_unique": 0,
             "is_generated": 0, "id_generation": "auto_inc", "comment": "", "column_default": None},
            {"name": "label", "datatype": "varchar(40)", "not_null": 1, "is_primary": 0,
             "is_unique": 0, "is_generated": 0, "id_generation": None,
             "comment": "shown to buyers", "column_default": None},
            {"name": "price", "datatype": "decimal(10,2)", "not_null": 0, "is_primary": 0,
             "is_unique": 0, "is_generated": 0, "id_generation": None, "comment": "",
             "column_default": None}],
        "constraints": [{"constraint_name": "PRIMARY", "constraint_type": "PRIMARY KEY",
                         "column_name": "id"}],
        "references": []},
    ("db.get_object_details", "store", "sale", "table"): {
        "basic": {"schema": "store", "name": "sale", "type": "table", "comment": ""},
        "columns": [
            {"name": "id", "datatype": "int(11)", "not_null": 1, "is_primary": 1, "is_unique": 0,
             "is_generated": 0, "id_generation": None, "comment": "", "column_default": None},
            {"name": "item_id", "datatype": "int(11)", "not_null": 0, "is_primary": 0,
             "is_unique": 0, "is_generated": 0, "id_generation": None, "comment": "",
             "column_default": None}],
        "constraints": [{"constraint_name": "PRIMARY", "constraint_type": "PRIMARY KEY",
                         "column_name": "id"},
                        {"constraint_name": "sale_ibfk_1", "constraint_type": "FOREIGN KEY",
                         "column_name": "item_id"}],
        "references": [{"position": 102, "name": "item", "ref_column_names": "item_id",
                        "reference_mapping": {"kind": "n:1", "constraint": "store.sale_ibfk_1",
                                              "to_many": False, "referenced_schema": "store",
                                              "referenced_table": "item",
                                              "column_mapping": [{"base": "item_id",
                                                                  "ref": "id"}]},
                        "table_schema": "store", "table_name": "sale"}]},
    ("db.get_object_details", "store", "cheap", "view"): {
        "basic": {"schema": "store", "name": "cheap", "type": "view"},
        "columns": [{"name": "id", "datatype": "int(11)"},
                    {"name": "label", "datatype": "varchar(40)"}]},
    ("db.get_object_details", "store", "restock", "procedure"): {
        "basic": {"schema": "store", "name": "restock", "type": "procedure"},
        "parameters": [{"name": "n", "mode": "IN", "datatype": "int(11)",
                        "parameter_default": None},
                       {"name": "done", "mode": "OUT", "datatype": "int(11)",
                        "parameter_default": None}],
        "returns": None},
}


def mcp_call_key(params):
    args = params["arguments"]
    key = (params["tool"],) + tuple(args[k] for k in ("schema_name", "object_name",
                                                       "object_type") if k in args)
    if "object_names" in args:
        key += ("names=" + ",".join(args["object_names"]),)
    for k in ("limit", "offset"):
        if k in args:
            key += ("%s=%d" % (k, args[k]),)
    if "name_prefix" in args:
        key += ("prefix=" + args["name_prefix"],)
    return key


OBJECT_TYPES = ("table", "view", "procedure", "function", "trigger", "event", "sequence")


def listing(params):
    """db.list_schemas' or db.list_objects' answer, made from the per-type
    lists in MCP_ANSWERS: object_type "all" with each row's type, the names
    starting with name_prefix (any case), by name, offset and limit."""
    args = params["arguments"]
    if params["tool"] == "db.list_schemas":
        rows = list(MCP_ANSWERS[("db.list_schemas",)])
        name = "schema_name"
    else:
        kind = args.get("object_type", "table")
        rows = []
        for t in (OBJECT_TYPES if kind == "all" else (kind,)):
            for o in MCP_ANSWERS.get(("db.list_objects", args["schema_name"], t), []):
                rows.append(dict(o, type=t) if kind == "all" else o)
        name = "name"
    prefix = args.get("name_prefix", "").lower()
    rows = sorted((r for r in rows if r[name].lower().startswith(prefix)),
                  key=lambda r: (r[name], r.get("type", "")))
    offset = args.get("offset", 0)
    return rows[offset:offset + args["limit"]] if "limit" in args else rows[offset:]


def schema_columns(schema, names=None):
    """db.get_schema_columns' answer, made from the db.list_objects and
    db.get_object_details answers in MCP_ANSWERS."""
    objects = []
    for kind in ("table", "view"):
        for o in MCP_ANSWERS[("db.list_objects", schema, kind)]:
            if names is not None and o["name"].lower() not in {n.lower() for n in names}:
                continue
            d = MCP_ANSWERS[("db.get_object_details", schema, o["name"], kind)]
            entry = {"name": o["name"], "type": kind, "comment": o.get("comment", ""),
                     "columns": d["columns"]}
            if kind == "table":
                keys = {}
                for c in d["constraints"]:
                    if c["constraint_type"] in ("PRIMARY KEY", "UNIQUE"):
                        keys.setdefault(c["constraint_name"], {
                            "name": c["constraint_name"], "type": c["constraint_type"],
                            "columns": []})["columns"].append(c["column_name"])
                entry["keys"] = list(keys.values())
                entry["foreign_keys"] = [
                    {"name": m["constraint"].split(".", 1)[-1],
                     "columns": [p["base"] for p in m["column_mapping"]],
                     "referenced_schema": m["referenced_schema"],
                     "referenced_table": m["referenced_table"],
                     "referenced_columns": [p["ref"] for p in m["column_mapping"]]}
                    for m in (r["reference_mapping"] for r in d["references"])
                    if m["kind"] == "n:1"]
            objects.append(entry)
    objects.sort(key=lambda o: o["name"])
    return {"schema": schema, "objects": objects}


def mcp_answer(params):
    """What the extension hands on for a mariadb/dbCall request."""
    if params["tool"] == "db.get_schema_columns":
        args = params["arguments"]
        answer = schema_columns(args["schema_name"], args.get("object_names"))
        if "limit" in args:
            offset = args.get("offset", 0)
            answer["has_more_pages"] = len(answer["objects"]) > offset + args["limit"]
            answer["objects"] = answer["objects"][offset:offset + args["limit"]]
        return answer
    if params["tool"] in ("db.list_schemas", "db.list_objects"):
        return listing(params)
    return MCP_ANSWERS[mcp_call_key(params)]


# How an extension without db.get_schema_columns refuses it.
NO_SCHEMA_COLUMNS = "the extension does not serve db.get_schema_columns"
# How a plugin without object_type "all" refuses it.
NO_ALL_TYPES = ("'all' is not a supported object type. Supported types are: table, view, "
                "function, procedure, sequence, trigger, event.")


def labels_when_read(c, pos, want="item", timeout=30):
    """Completion labels at `pos` once `want` is among them, or at the end."""
    deadline = time.monotonic() + timeout
    while True:
        r = c.request("textDocument/completion", {"textDocument": {"uri": URI},
                                                  "position": pos})
        labels = [i["label"] for i in r["items"]]
        if want in labels or time.monotonic() > deadline:
            return labels
        time.sleep(0.1)


class Mcp_mode(unittest.TestCase):
    """`mariadb-lsp lsp --mcp`: the catalog of a document's connection is
    read through the client, which answers mariadb/dbCall requests from
    MariaDB Shell's MCP server; here, from MCP_ANSWERS.  No server and no
    secret store are needed."""

    CONNECTION = "mariadb://app@db.example.com:3306"
    # Whether the client serves db.get_schema_columns, and db.list_objects
    # of object_type "all".
    SCHEMA_COLUMNS = True
    ALL_TYPES = True

    def setUp(self):
        self.client = Client(BINARY, args=["--mcp"])
        self.calls = []

        def answer(msg):
            self.assertEqual(msg["method"], "mariadb/dbCall")
            params = msg["params"]
            self.assertEqual(params["connection"], self.CONNECTION)
            self.calls.append(mcp_call_key(params))
            if params["tool"] == "db.get_schema_columns" and not self.SCHEMA_COLUMNS:
                raise Request_error(NO_SCHEMA_COLUMNS, data={"permanent": True})
            if params["arguments"].get("object_type") == "all" and not self.ALL_TYPES:
                raise Request_error(NO_ALL_TYPES, data={"permanent": True})
            return mcp_answer(params)

        self.client.request_handler = answer
        self.client.initialize()

    def tearDown(self):
        self.assertEqual(self.client.close(), 0)

    def connect(self, text, schema="store"):
        c = self.client
        c.open(URI, text)
        mark = c.mark()
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                             "connection": self.CONNECTION,
                                             "currentSchema": schema})
        return mark

    def labels(self, pos):
        r = self.client.request("textDocument/completion",
                                {"textDocument": {"uri": URI}, "position": pos})
        return sorted(i["label"] for i in r["items"])

    def test_the_catalog_comes_through_the_client(self):
        c = self.client
        text, pos = split_cursor('CREATE TABLE "t2" (x INT);\nSELECT i.|id FROM item i;\n')
        mark = self.connect(text)
        # The sql_mode arrived with the catalog: "t2" is an identifier now.
        c.wait_notification("textDocument/publishDiagnostics",
                            lambda p: p["uri"] == URI and p["diagnostics"] == [], 30, mark)
        self.assertEqual(self.labels(pos), ["id", "label", "price"])
        h = c.request("textDocument/hover", {"textDocument": {"uri": URI},
                                             "position": position_of(text, "item i")})
        self.assertIn("**table** `store`.`item`", h["contents"]["value"])
        self.assertIn("From the connected server.", h["contents"]["value"])
        # The reading read the schema names, a page of them; the document's
        # schema was listed up front, its tables and views (one call for
        # every type where the tool lists "all"); the details were read for
        # what the requests used - item, once - and for nothing else.
        self.assertEqual(self.calls[0], ("db.execute_sql",))
        self.assertEqual(self.calls[1], ("db.list_schemas", "limit=1001"))
        listings = [k for k in self.calls if k[0] == "db.list_objects"]
        if self.ALL_TYPES:
            self.assertEqual(listings, [("db.list_objects", "store", "all", "limit=1001")])
        else:
            self.assertEqual(listings, [("db.list_objects", "store", "all", "limit=1001"),
                                        ("db.list_objects", "store", "table", "limit=1001"),
                                        ("db.list_objects", "store", "view", "limit=1001")])
        details = [k for k in self.calls
                   if k[0] in ("db.get_object_details", "db.get_schema_columns")]
        if self.SCHEMA_COLUMNS:
            self.assertEqual(details, [("db.get_schema_columns", "store", "names=item")])
        else:
            self.assertEqual(details, [("db.get_schema_columns", "store", "names=item"),
                                       ("db.get_object_details", "store", "item", "table")])
        sig = c.request("textDocument/signatureHelp", {
            "textDocument": {"uri": URI}, "position": pos})
        self.assertIsNone(sig)

    def test_an_ssh_connection_comes_through_the_client(self):
        # The client's MariaDB Shell opens the tunnel; the server asks for
        # the URI as it is, and refuses nothing (no window/showMessage).
        c = self.client
        self.CONNECTION = "mariadb+ssh://app@db.internal:3306?ssh-host=bastion.example.com"
        text, pos = split_cursor("SELECT * FROM |")
        mark = self.connect(text)
        self.assertIn("item", labels_when_read(c, pos))
        with c.cond:
            shown = [m for _, m in c.notifications[mark:] if m["method"] == "window/showMessage"]
        self.assertEqual(shown, [])

    def test_a_routine_is_read_when_its_signature_is_wanted(self):
        c = self.client
        text, pos = split_cursor("CALL restock(|")
        self.connect(text)
        deadline = time.monotonic() + 30
        sig = None
        while sig is None and time.monotonic() < deadline:
            sig = c.request("textDocument/signatureHelp", {"textDocument": {"uri": URI},
                                                           "position": pos})
            time.sleep(0.1)
        self.assertIsNotNone(sig)
        self.assertEqual(sig["signatures"][0]["label"], "restock(IN n int(11), OUT done int(11))")
        self.assertIn(("db.get_object_details", "store", "restock", "procedure"), self.calls)

    def test_refresh_asks_again(self):
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        self.connect(text)
        deadline = time.monotonic() + 30
        while "item" not in self.labels(pos) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("cheap", self.labels(pos))
        before = len(self.calls)
        MCP_ANSWERS[("db.list_objects", "store", "table")].append({"name": "fresh", "comment": ""})
        MCP_ANSWERS[("db.get_object_details", "store", "fresh", "table")] = {
            "basic": {"schema": "store", "name": "fresh", "type": "table"},
            "columns": [], "constraints": [], "references": []}
        try:
            c.request("mariadb/refreshCatalog", {"textDocument": {"uri": URI}})
            deadline = time.monotonic() + 30
            while "fresh" not in self.labels(pos) and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertIn("fresh", self.labels(pos))
            self.assertGreater(len(self.calls), before)
        finally:
            MCP_ANSWERS[("db.list_objects", "store", "table")].pop()
            del MCP_ANSWERS[("db.get_object_details", "store", "fresh", "table")]

    def test_a_refresh_after_a_run_reads_again_what_it_changed(self):
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        self.connect(text)
        deadline = time.monotonic() + 30
        while "item" not in self.labels(pos) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("item", self.labels(pos))

        def calls_after(sql, schema="store"):
            before = len(self.calls)
            c.request("mariadb/refreshCatalog", {"textDocument": {"uri": URI}, "sql": sql,
                                                 "currentSchema": schema})
            time.sleep(0.5)
            return self.calls[before:]

        # No DDL: nothing is read.
        self.assertEqual(calls_after("INSERT INTO item VALUES (1, 'x', 2);\nSELECT 1;"), [])
        # DDL in a schema nothing was read of: nothing either.
        self.assertEqual(calls_after("CREATE TABLE other.t (id INT);"), [])
        # DDL in store: what had been read of it, and no reading.
        MCP_ANSWERS[("db.list_objects", "store", "table")].append({"name": "fresh", "comment": ""})
        try:
            calls = calls_after("USE store;\nCREATE TABLE fresh (id INT);")
            self.assertTrue(calls)
            self.assertNotIn(("db.execute_sql",), calls)
            self.assertTrue(all(k[0] != "db.list_schemas" for k in calls), calls)
            self.assertTrue(all(k[1] == "store" for k in calls), calls)
            deadline = time.monotonic() + 30
            while "fresh" not in self.labels(pos) and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertIn("fresh", self.labels(pos))
            # A schema created: the schema list too.
            calls = calls_after("CREATE DATABASE brand_new;", "")
            self.assertEqual(calls, [("db.list_schemas", "limit=1001")])
        finally:
            MCP_ANSWERS[("db.list_objects", "store", "table")].pop()

    def test_requests_waiting_for_details_hold_no_thread(self):
        c = self.client
        held = []
        answer = c.request_handler

        def hold(msg):
            if msg["params"]["tool"] == "db.get_object_details" or (
                    msg["params"]["tool"] == "db.get_schema_columns" and self.SCHEMA_COLUMNS):
                held.append(msg)
                return Client.NO_ANSWER
            return answer(msg)

        c.request_handler = hold
        text = "SELECT label FROM item;\n"
        self.connect(text)
        hover = {"textDocument": {"uri": URI}, "position": position_of(text, "item")}
        # Hovers until one meets the stub, once the catalog's names are read.
        rids = []
        deadline = time.monotonic() + 30
        while not held and time.monotonic() < deadline:
            rids.append(c.request_async("textDocument/hover", hover))
            time.sleep(0.05)
        self.assertTrue(held)
        # More than the request pool has threads wait for the same details,
        # and other requests are still answered at once.
        rids += [c.request_async("textDocument/hover", hover) for _ in range(8)]
        t0 = time.monotonic()
        c.request("textDocument/foldingRange", {"textDocument": {"uri": URI}})
        self.assertLess(time.monotonic() - t0, 1.0)
        with c.cond:
            for msg in held:
                c._send({"jsonrpc": "2.0", "id": msg["id"],
                         "result": mcp_answer(msg["params"])})
        last = None
        for rid in rids:
            last = c.wait_response(rid, timeout=10)
        self.assertIn("label", last["contents"]["value"])

    def test_a_permanent_failure_is_reported_once_and_not_retried(self):
        c = self.client

        def refuse(msg):
            self.calls.append(mcp_call_key(msg["params"]))
            raise Request_error("mariadb://app@db.example.com:3306 is not a configured "
                                "connection", data={"permanent": True})

        c.request_handler = refuse
        self.connect("SELECT 1;")
        msg, _ = c.wait_notification("window/showMessage",
                                     lambda p: "not a configured connection" in p["message"], 30)
        self.assertEqual(msg["type"], 2)
        time.sleep(0.5)
        self.assertEqual(len(self.calls), 1)

    def test_a_failure_that_may_pass_is_retried(self):
        c = self.client
        attempts = []

        def flaky(msg):
            attempts.append(msg["params"]["tool"])
            if len(attempts) == 1:
                raise Request_error("the MCP server is starting")
            return mcp_answer(msg["params"])

        c.request_handler = flaky
        text, pos = split_cursor("SELECT * FROM |")
        self.connect(text)
        # The first retry comes after 5 s.
        deadline = time.monotonic() + 30
        while "item" not in self.labels(pos) and time.monotonic() < deadline:
            time.sleep(0.2)
        self.assertIn("item", self.labels(pos))
        self.assertEqual(attempts[:2], ["db.execute_sql", "db.execute_sql"])

    def test_shutdown_while_the_client_has_not_answered(self):
        c = self.client
        asked = []

        def hold(msg):
            asked.append(msg["params"]["tool"])
            return Client.NO_ANSWER

        c.request_handler = hold
        self.connect("SELECT 1;")
        deadline = time.monotonic() + 10
        while not asked and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(asked, ["db.execute_sql"])
        # tearDown closes: the catalog thread waiting on the answer is let
        # go, and the server exits with 0.


class Mcp_mode_without_schema_columns(Mcp_mode):
    """As Mcp_mode, with a client that refuses db.get_schema_columns and
    db.list_objects of object_type "all" for good, as an older extension or
    MCP server does: tables and views are read one db.get_object_details
    call each, and listings take a call per type."""

    SCHEMA_COLUMNS = False
    ALL_TYPES = False

    def test_the_tool_is_not_asked_for_again(self):
        c = self.client
        text, pos = split_cursor("SELECT i.| FROM item i JOIN sale s ON s.item_id = i.id;\n")
        self.connect(text)
        self.assertIn("label", labels_when_read(c, pos, want="label"))
        pos2 = position_of(text, "sale s")
        deadline = time.monotonic() + 30
        while (("db.get_object_details", "store", "sale", "table") not in self.calls
               and time.monotonic() < deadline):
            c.request("textDocument/hover", {"textDocument": {"uri": URI}, "position": pos2})
            time.sleep(0.1)
        asked = [k for k in self.calls if k[0] == "db.get_schema_columns"]
        self.assertEqual(len(asked), 1)


@unittest.skipUnless(sandbox.mariadbd() and sandbox.shell_bin_dir(),
                     "needs mariadbd and MariaDB Shell with its login-path helper")
class Live_connection(unittest.TestCase):
    """A sandbox server and a private secret store: the catalog, sql_mode and
    version come from the server named by mariadb/documentContext."""

    @classmethod
    def setUpClass(cls):
        cls.server = sandbox.Sandbox(
            sql_mode="ANSI_QUOTES,STRICT_TRANS_TABLES",
            setup_sql="CREATE USER app@'%' IDENTIFIED BY 'app pw'; GRANT ALL ON *.* TO app@'%';"
                      "CREATE DATABASE store; CREATE TABLE store.item (id INT PRIMARY KEY, "
                      "label VARCHAR(40) NOT NULL COMMENT 'shown to buyers', price DECIMAL(10,2));"
                      "CREATE VIEW store.cheap AS SELECT id, label FROM store.item;"
                      "CREATE PROCEDURE store.restock(IN n INT, OUT done INT) SELECT n;")
        cls.secrets = sandbox.Secret_store()
        cls.uri = "app@127.0.0.1:%d" % cls.server.port
        # As the MCP server stores it: a URI key, the password marked raw.
        cls.secrets.store("generic", "MCP:CONN:" + cls.uri, "rapp pw")

    @classmethod
    def tearDownClass(cls):
        cls.secrets.close()
        cls.server.stop()

    def setUp(self):
        self.client = Client(BINARY)
        self.client.initialize({"shellBinDir": self.secrets.bin})

    def tearDown(self):
        self.assertEqual(self.client.close(), 0)

    def test_catalog_sql_mode_and_names_from_the_server(self):
        c = self.client
        text, pos = split_cursor('CREATE TABLE "t2" (x INT);\nSELECT i.|id FROM item i;\n')
        c.open(URI, text)
        # Without the server's ANSI_QUOTES, "t2" is a string: a syntax error.
        self.assertEqual(len(c.diagnostics(URI)), 1)
        mark = c.mark()
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                             "connection": "mariadb://" + self.uri,
                                             "currentSchema": "store"})
        # The server's sql_mode arrives with its catalog: checked again.
        c.wait_notification("textDocument/publishDiagnostics",
                            lambda p: p["uri"] == URI and p["diagnostics"] == [], 30, mark)
        r = c.request("textDocument/completion", {"textDocument": {"uri": URI}, "position": pos})
        self.assertEqual(sorted(i["label"] for i in r["items"]), ["id", "label", "price"])
        h = c.request("textDocument/hover", {"textDocument": {"uri": URI},
                                             "position": position_of(text, "item i")})
        self.assertIn("**table** `store`.`item`", h["contents"]["value"])
        self.assertIn("From the connected server.", h["contents"]["value"])
        # Live objects have no location.
        self.assertIsNone(c.request("textDocument/definition", {
            "textDocument": {"uri": URI}, "position": position_of(text, "item i")}))

    def test_refresh_reads_new_tables(self):
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        c.open(URI, text)
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                             "connection": self.uri, "currentSchema": "store"})

        def labels():
            r = c.request("textDocument/completion", {"textDocument": {"uri": URI},
                                                      "position": pos})
            return [i["label"] for i in r["items"]]

        deadline = time.monotonic() + 30
        while "item" not in labels() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("cheap", labels())
        self.server.sql("CREATE TABLE store.fresh (a INT)")
        self.assertNotIn("fresh", labels())
        c.request("mariadb/refreshCatalog", {"textDocument": {"uri": URI}})
        deadline = time.monotonic() + 30
        while "fresh" not in labels() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("fresh", labels())

    def test_a_new_refresh_interval_applies_to_connections_already_read(self):
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        c.open(URI, text)
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                             "connection": self.uri, "currentSchema": "store"})

        def labels():
            r = c.request("textDocument/completion", {"textDocument": {"uri": URI},
                                                      "position": pos})
            return [i["label"] for i in r["items"]]

        deadline = time.monotonic() + 30
        while "item" not in labels() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("item", labels())
        # Read once, then only when asked: until the interval is set.
        c.notify("workspace/didChangeConfiguration",
                 {"settings": {"mariadb": {"catalogRefreshSeconds": 1}}})
        self.server.sql("CREATE TABLE store.ticked (a INT)")
        deadline = time.monotonic() + 30
        while "ticked" not in labels() and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertIn("ticked", labels())

    def test_a_connection_without_a_password_is_reported_once(self):
        c = self.client
        c.open(URI, "SELECT 1;")
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                             "connection": "nobody@127.0.0.1:%d" % self.server.port})
        msg, _ = c.wait_notification("window/showMessage",
                                     lambda p: "connection not configured" in p["message"], 30)
        self.assertEqual(msg["type"], 2)

    def test_a_password_in_the_uri_is_refused(self):
        c = self.client
        c.open(URI, "SELECT 1;")
        c.notify("mariadb/documentContext", {
            "textDocument": {"uri": URI},
            "connection": "app:app%%20pw@127.0.0.1:%d" % self.server.port})
        msg, _ = c.wait_notification("window/showMessage",
                                     lambda p: "must not hold a password" in p["message"], 30)
        self.assertNotIn("app%20pw", msg["message"])
        self.assertNotIn("app pw", msg["message"])

    def test_a_password_stored_later_is_used(self):
        self.server.sql("CREATE USER late@'%' IDENTIFIED BY 'late pw';"
                        "GRANT SELECT ON store.* TO late@'%';")
        uri = "late@127.0.0.1:%d" % self.server.port
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        c.open(URI, text)
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI}, "connection": uri,
                                             "currentSchema": "store"})
        c.wait_notification("window/showMessage",
                            lambda p: "connection not configured" in p["message"], 30)
        self.secrets.store("generic", "MCP:CONN:" + uri, "rlate pw")
        # Asked for again: no restart needed.
        c.request("mariadb/refreshCatalog", {"textDocument": {"uri": URI}})
        self.assertIn("item", labels_when_read(c, pos))

    def test_a_refused_password_is_not_tried_again_until_it_changes(self):
        self.server.sql("CREATE USER moved@'%' IDENTIFIED BY 'new pw';"
                        "GRANT SELECT ON store.* TO moved@'%';")
        uri = "moved@127.0.0.1:%d" % self.server.port
        self.secrets.store("generic", "MCP:CONN:" + uri, "rold pw")
        c = self.client
        text, pos = split_cursor("SELECT * FROM |")
        c.open(URI, text)
        c.notify("mariadb/documentContext", {"textDocument": {"uri": URI}, "connection": uri,
                                             "currentSchema": "store"})
        msg, _ = c.wait_notification("window/showMessage",
                                     lambda p: "stored password was refused" in p["message"], 30)
        self.assertNotIn("old pw", msg["message"])
        denied = self.server.query("SHOW GLOBAL STATUS LIKE 'Access_denied_errors'")
        # The first retry comes after 5 s: it reads the store, and does not
        # log in with the password the server refused.
        time.sleep(6)
        self.assertEqual(self.server.query("SHOW GLOBAL STATUS LIKE 'Access_denied_errors'"),
                         denied)
        # The next one (10 s later) finds the new password.
        self.secrets.store("generic", "MCP:CONN:" + uri, "rnew pw")
        self.assertIn("item", labels_when_read(c, pos, timeout=20))

    def test_new_secret_store_settings_reach_connections_already_named(self):
        c = Client(BINARY)
        try:
            c.initialize({"shellBinDir": os.path.join(self.secrets.dir, "nothing")})
            text, pos = split_cursor("SELECT * FROM |")
            c.open(URI, text)
            c.notify("mariadb/documentContext", {"textDocument": {"uri": URI},
                                                 "connection": self.uri,
                                                 "currentSchema": "store"})
            c.wait_notification("window/showMessage",
                                lambda p: "connection not configured" in p["message"], 30)
            c.notify("workspace/didChangeConfiguration",
                     {"settings": {"mariadb": {"shellBinDir": self.secrets.bin}}})
            self.assertIn("item", labels_when_read(c, pos))
        finally:
            self.assertEqual(c.close(), 0)

    def test_cli_password(self):
        with tempfile.NamedTemporaryFile("w", suffix=".sql", delete=False) as f:
            f.write("USE store;\nSELECT lable FROM item;\n")
        port = self.server.port
        base = [BINARY, "check", "--shell-bin-dir", self.secrets.bin]
        try:
            r = subprocess.run(base + ["--connection", "app:app%%20pw@127.0.0.1:%d" % port, f.name],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 2)
            self.assertIn("must not hold a password", r.stderr)
            self.assertNotIn("app%20pw", r.stderr)
            # An SSH URI is refused before any password is asked for.
            r = subprocess.run(base + ["--connection", "mariadb+ssh://app@127.0.0.1:%d" % port,
                                       "-p", f.name], capture_output=True, text=True)
            self.assertEqual(r.returncode, 2)
            self.assertIn("SSH tunnels", r.stderr)
            r = subprocess.run(base + ["--connection", "nobody@127.0.0.1:%d" % port, "-psecret",
                                       f.name], capture_output=True, text=True)
            self.assertEqual(r.returncode, 2)
            self.assertIn("-p takes no value", r.stderr)
            # Without a terminal there is nobody to ask.
            r = subprocess.run(base + ["--connection", "nobody@127.0.0.1:%d" % port, "-p", f.name],
                               capture_output=True, text=True, stdin=subprocess.DEVNULL,
                               start_new_session=True)
            self.assertEqual(r.returncode, 2)
            self.assertIn("-p needs a password typed on a terminal", r.stderr)
            if os.name == "nt":
                return
            # On a terminal: asked, not echoed.
            fd, tty = os.openpty()
            proc = subprocess.Popen(base + ["--connection", "app@127.0.0.1:%d" % port, "-p",
                                            f.name], stdin=tty, stdout=tty, stderr=tty,
                                    start_new_session=True)
            os.close(tty)
            out = b""
            while b"Password for" not in out:
                out += os.read(fd, 1024)
            os.write(fd, b"app pw\n")
            while True:
                try:
                    chunk = os.read(fd, 1024)
                except OSError:
                    break
                if not chunk:
                    break
                out += chunk
            os.close(fd)
            text = out.decode()
            self.assertEqual(proc.wait(10), 0, text)
            self.assertIn("Password for mariadb://app@127.0.0.1:%d: " % port, text)
            self.assertNotIn("app pw", text)
            self.assertIn("unknown column `lable` in table `item`", text)
        finally:
            os.unlink(f.name)

    def test_cli(self):
        env = dict(os.environ)
        with tempfile.NamedTemporaryFile("w", suffix=".sql", delete=False) as f:
            f.write('USE store;\nSELECT "label", lable FROM item;\nSELECT * FROM nothing;\n')
        try:
            r = subprocess.run([BINARY, "check", "--shell-bin-dir", self.secrets.bin,
                                "--connection", self.uri, f.name],
                               capture_output=True, text=True, env=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("2:17: warning: unknown column `lable` in table `item`", r.stdout)
            self.assertIn("3:15: warning: unknown table `nothing`", r.stdout)
            r = subprocess.run([BINARY, "connections", "--shell-bin-dir", self.secrets.bin,
                                "--format", "json"], capture_output=True, text=True, env=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            # Other tests store connections of their own in the shared store.
            self.assertIn({"kind": "mcp", "uri": self.uri, "normalized": "mariadb://" + self.uri},
                          json.loads(r.stdout))
        finally:
            os.unlink(f.name)


if __name__ == "__main__":
    unittest.main()
