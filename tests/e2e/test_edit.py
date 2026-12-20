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

"""End-to-end tests of `mariadb-lsp edit` (docs/edit-format.md): the edits are
applied here as msm applies them, and `mariadb-lsp outline` of the edited
files must equal the outline the command returned."""

import json
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(__file__))
from test_lsp import BINARY, FIXTURES  # noqa: E402
import sandbox  # noqa: E402

MRS_PROJECT = pathlib.Path(os.environ.get(
    "MDBLS_MRS_PROJECT",
    pathlib.Path.home() / "git" / "mariadb-shell-diagrams" / "mysqlshdk" / "libs" / "mrs"
    / "db_schema" / "mariadb_rest_service.msm.project"))


def line_starts(text):
    """The offset of each line, as LSP counts lines ("\\n", "\\r\\n", "\\r")."""
    starts = [0]
    for m in re.finditer(r"\r\n|\r|\n", text):
        starts.append(m.end())
    return starts


def offset(text, starts, position):
    """An LSP position (UTF-16 character) as an index into `text`."""
    i = starts[position["line"]] if position["line"] < len(starts) else len(text)
    units = position["character"]
    while units > 0 and i < len(text) and text[i] not in "\r\n":
        units -= 2 if ord(text[i]) > 0xFFFF else 1
        i += 1
    return i


def apply_edits(text, edits):
    """`text` with LSP-range edits applied, back to front."""
    starts = line_starts(text)
    spans = [(offset(text, starts, e["range"]["start"]), offset(text, starts, e["range"]["end"]),
              e["new_text"]) for e in edits]
    for (b, e, _), (b2, _, _) in zip(spans, spans[1:]):
        assert e <= b2, "edits overlap or are not sorted"
    for b, e, t in reversed(spans):
        text = text[:b] + t + text[e:]
    return text


class Edit_project:
    """A copy of an MSM project's development folder and its script."""

    def __init__(self, test, development, script_name, blank=None):
        self.dir = pathlib.Path(tempfile.mkdtemp(prefix="mdbls-edit-"))
        test.addCleanup(shutil.rmtree, self.dir, True)
        self.dev = self.dir / "development"
        shutil.copytree(development, self.dev)
        self.script_path = self.dev / script_name
        # Read and written as bytes: the files keep their own line breaks.
        self.script = self.script_path.read_bytes().decode()
        if blank:
            # As msm blanks Section 160: the lines stay, positions match.
            self.script = re.sub(blank, lambda m: "", self.script, flags=re.M)

    def run(self, *args, stdin=None, edits=None):
        if edits is not None:
            request = self.dir / "request.json"
            request.write_text(json.dumps(edits))
            args = ("--edits", str(request)) + args
        return subprocess.run([BINARY, *args], input=(self.script if stdin is None else stdin).encode(),
                              capture_output=True, timeout=120)

    def edit(self, edits, schema, **request):
        answer = self.run("edit", "--source-dir", str(self.dev), "-",
                          edits={"format": 1, "schema": schema, "edits": edits, **request})
        return answer.returncode, json.loads(answer.stdout)

    def apply(self, result):
        """Writes the edits to the files; the script's go to self.script."""
        for f in result["files"]:
            if f["file"] == "-":
                self.script = apply_edits(self.script, f["edits"])
            else:
                path = self.dev / f["file"]
                path.write_bytes(apply_edits(path.read_bytes().decode(), f["edits"]).encode())

    def outline(self):
        answer = self.run("outline", "--source-dir", str(self.dev), "-")
        return json.loads(answer.stdout)


def help_ops():
    """The ops on the `edit ops:` line of --help."""
    answer = subprocess.run([BINARY, "--help"], capture_output=True, text=True)
    return re.search(r"(?m)^ +edit ops: (.*)$", answer.stdout).group(1).split()


def table_names(outline):
    return [t["name"] for s in outline["schemas"] for t in s["tables"]]


class Edit_fixture(unittest.TestCase):
    def setUp(self):
        self.p = Edit_project(self, FIXTURES / "msm" / "development", "shop_next.sql")

    def test_help_names_the_command(self):
        # msm detects support by this line.
        answer = subprocess.run([BINARY, "--help"], capture_output=True, text=True)
        self.assertRegex(answer.stdout, r"(?m)^  edit ")
        # And the ops it does by this one.
        ops = help_ops()
        self.assertIn("rename_table", ops)
        self.assertIn("add_table", ops)
        self.assertIn("drop_routine", ops)
        self.assertIn("set_primary_key", ops)
        for op in ("add_trigger", "drop_trigger", "rename_trigger", "add_event", "drop_event", "rename_event",
                   "add_sequence", "drop_sequence", "rename_sequence", "rename_schema"):
            self.assertIn(op, ops)

    def test_ops_as_json(self):
        # What msm reads: a binary that answers `edit --ops` also tags its
        # migration statements.
        answer = subprocess.run([BINARY, "edit", "--ops"], capture_output=True, text=True)
        self.assertEqual(answer.returncode, 0, answer.stderr)
        listed = json.loads(answer.stdout)
        self.assertEqual(listed["format"], 1)
        self.assertEqual(listed["ops"], help_ops())
        # The request's merge_alters is understood, and the add ops' at and form.
        self.assertIs(listed["merge_alters"], True)
        self.assertIs(listed["placement"], True)
        # And the request's referenced_schemas.
        self.assertIs(listed["referenced_schemas"], True)
        # And modify_column's after and first.
        self.assertIs(listed["column_moves"], True)
        # And edit --fold.
        self.assertIs(listed["fold_migration"], True)
        # In any order of the arguments.
        self.assertEqual(subprocess.run([BINARY, "--ops", "edit"], capture_output=True, text=True).stdout,
                         answer.stdout)

    def test_rename_across_includes(self):
        code, result = self.p.edit([
            {"op": "rename_table", "table": "customer", "new_name": "client"},
            {"op": "rename_column", "table": "client", "column": "name", "new_name": "full_name"},
        ], "shop")
        self.assertEqual(code, 0, result)
        files = {f["file"]: f["edits"] for f in result["files"]}
        self.assertEqual(sorted(files), ["sections/140_tables.sql", "sections/150_routines.sql",
                                         "sections/170_roles.sql"])
        self.assertEqual(result["migration"], [
            {"edit": 0, "sql": "RENAME TABLE `customer` TO `client`",
             "action": "rename", "object": "table", "name": "customer", "new_name": "client"},
            {"edit": 1, "sql": "ALTER TABLE `client` RENAME COLUMN `name` TO `full_name`",
             "action": "rename", "object": "column", "name": "name", "table": "client", "new_name": "full_name"}])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        self.assertIn("client", table_names(result["outline"]))
        self.assertNotIn("customer", table_names(result["outline"]))
        tables = (self.p.dev / "sections" / "140_tables.sql").read_text()
        self.assertIn("CREATE TABLE client (", tables)
        self.assertIn("  full_name VARCHAR(40)", tables)
        self.assertIn("REFERENCES client (id)", tables)

    def test_rename_schema(self):
        # The script writes the schema with MSM placeholders; 170_roles.sql
        # names a bare `shop`, which is another schema once msm substitutes
        # them.  Each rename takes only its own.
        code, result = self.p.edit([{"op": "rename_schema", "schema": "shop", "new_name": "shop_ro"}], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual([f["file"] for f in result["files"] if f["edits"]], ["sections/170_roles.sql"])
        self.p.apply(result)
        self.assertIn("GRANT SELECT ON shop_ro.customer TO shop_reader;",
                      (self.p.dev / "sections" / "170_roles.sql").read_text())
        old = "/*<msm:schema_prefix>*/shop/*<msm:schema_postfix>*/"
        new = "/*<msm:schema_prefix>*/store/*<msm:schema_postfix>*/"
        code, result = self.p.edit([{"op": "rename_schema", "schema": old, "new_name": new}], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual(result["migration"], [])
        self.assertEqual([f["file"] for f in result["files"] if f["edits"]], ["-"])
        self.p.apply(result)
        self.assertIn("USE " + new + ";", self.p.script)
        self.assertEqual(self.p.outline(), result["outline"])

    def test_all_or_nothing(self):
        code, result = self.p.edit([
            {"op": "rename_table", "table": "customer", "new_name": "client"},
            {"op": "rename_column", "table": "customer", "column": "name", "new_name": "n"},
        ], "shop")
        self.assertEqual(code, 1)
        self.assertEqual(result, {"error": {"edit": 1, "kind": "unknown-object",
                                            "message": "there is no table `customer`"}})

    def test_errors(self):
        cases = [
            ([{"op": "rename_table", "table": "customer", "new_name": "orders"}], "name-taken"),
            ([{"op": "rename_table", "table": "customer", "new_name": "customer_orders"}], "name-taken"),
            ([{"op": "rename_column", "table": "customer", "column": "id", "new_name": "NAME"}],
             "name-taken"),
            ([{"op": "add_index", "table": "customer", "index": {"kind": "primary", "columns": ["name"]}}],
             "name-taken"),
            ([{"op": "drop_index", "table": "customer", "kind": "primary"}], "referenced"),
            ([{"op": "drop_table", "table": "customer"}], "referenced"),
            ([{"op": "add_table", "table": {"name": "x", "columns": [{"name": "a", "type": "INTT"}]}}],
             "bad-request"),
            ([{"op": "rename_tables", "table": "customer"}], "unsupported"),
            ([{"op": "rename_table", "table": "customer"}], "bad-request"),
        ]
        for edits, kind in cases:
            code, result = self.p.edit(edits, "shop")
            self.assertEqual(code, 1, edits)
            self.assertEqual(result["error"]["kind"], kind, edits)
            self.assertEqual(result["error"]["edit"], 0, edits)

    def test_routine_rename(self):
        # Section 150 as MSM writes it: dropped, then created.
        routines = self.p.dev / "sections" / "150_routines.sql"
        routines.write_text(routines.read_text().replace(
            "CREATE FUNCTION order_count", "DROP FUNCTION IF EXISTS order_count%%\nCREATE FUNCTION order_count"))
        code, result = self.p.edit([{"op": "rename_routine", "routine": "order_count",
                                     "new_name": "orders_of"}], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual(result["migration"][0], {"edit": 0, "sql": "DROP FUNCTION `order_count`", "action": "drop",
                                                  "object": "function", "name": "order_count"})
        self.assertTrue(result["migration"][1]["sql"].startswith("CREATE FUNCTION orders_of(c INT)"))
        self.assertEqual((result["migration"][1]["action"], result["migration"][1]["object"],
                          result["migration"][1]["name"]), ("create", "function", "orders_of"))
        self.assertEqual([n["kind"] for n in result["notes"]], ["routine-recreated"])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        self.assertIn("DROP FUNCTION IF EXISTS orders_of%%\nCREATE FUNCTION orders_of(", routines.read_text())

    def checks(self):
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())

    def test_add_table_and_columns(self):
        code, result = self.p.edit([
            {"op": "add_table", "table": {
                "name": "product",
                "columns": [{"name": "id", "type": "INT", "nullable": False},
                            {"name": "price", "type": "DECIMAL(10,2)"}],
                "indexes": [{"kind": "primary", "columns": ["id"]}]}},
            {"op": "add_column", "table": "orders",
             "column": {"name": "product_id", "type": "INT", "nullable": False}},
            # customer's last column comes from an ALTER TABLE.
            {"op": "add_column", "table": "customer", "column": {"name": "phone", "type": "VARCHAR(20)"}},
            {"op": "modify_column", "table": "customer", "column": "name",
             "new_column": {"name": "name", "type": "VARCHAR(80)", "nullable": False}},
        ], "shop")
        self.assertEqual(code, 0, result)
        # The new table goes after the last one, which 180_extra.sql defines.
        self.assertEqual([f["file"] for f in result["files"]],
                         ["sections/140_tables.sql", "sections/180_extra.sql"])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        tables = (self.p.dev / "sections" / "140_tables.sql").read_text()
        self.assertIn("ALTER TABLE customer ADD COLUMN email VARCHAR(80);\n"
                      "ALTER TABLE customer ADD COLUMN phone VARCHAR(20) AFTER email;\n", tables)
        self.assertIn("  customer_id INT,\n  product_id INT NOT NULL,\n", tables)
        extra = (self.p.dev / "sections" / "180_extra.sql").read_text()
        self.assertIn("CREATE TABLE note (id INT);\nCREATE TABLE product (\n  id INT NOT NULL,\n", extra)
        # The footer the slice leaves out is still last.
        self.assertTrue(tables.endswith("-- footer\n"))
        self.assertEqual([m["sql"] for m in result["migration"]][1:], [
            "ALTER TABLE `orders` ADD COLUMN `product_id` INT NOT NULL",
            "ALTER TABLE `customer` ADD COLUMN `phone` VARCHAR(20)",
            "ALTER TABLE `customer` MODIFY COLUMN `name` VARCHAR(80) NOT NULL"])
        self.checks()

    def test_merged_alters(self):
        edits = [
            {"op": "add_column", "table": "customer", "column": {"name": "phone", "type": "VARCHAR(20)"}},
            {"op": "add_column", "table": "orders", "column": {"name": "qty", "type": "INT"}},
            {"op": "add_index", "table": "customer", "index": {"name": "ix_phone", "kind": "index",
                                                               "columns": ["phone"]}},
        ]
        code, plain = self.p.edit(edits, "shop")
        self.assertEqual(code, 0, plain)
        self.assertEqual(len(plain["migration"]), 3)
        self.assertNotIn("clauses", plain["migration"][0])
        code, result = self.p.edit(edits, "shop", merge_alters=True)
        self.assertEqual(code, 0, result)
        # The same files; customer's statements merge past orders'.
        self.assertEqual(result["files"], plain["files"])
        self.assertEqual(result["migration"], [
            {"edit": 0, "edits": [0, 2], "action": "alter", "object": "table", "name": "customer", "table": "customer",
             "sql": "ALTER TABLE `customer` ADD COLUMN `phone` VARCHAR(20), ADD INDEX `ix_phone` (`phone`)",
             "spec": "ADD COLUMN `phone` VARCHAR(20), ADD INDEX `ix_phone` (`phone`)",
             "clauses": [{"edit": 0, "spec": "ADD COLUMN `phone` VARCHAR(20)", "action": "add", "object": "column",
                          "name": "phone", "table": "customer"},
                         {"edit": 2, "spec": "ADD INDEX `ix_phone` (`phone`)", "action": "add", "object": "index",
                          "name": "ix_phone", "table": "customer"}]},
            {"edit": 1, "edits": [1], "action": "add", "object": "column", "name": "qty", "table": "orders",
             "sql": "ALTER TABLE `orders` ADD COLUMN `qty` INT", "spec": "ADD COLUMN `qty` INT",
             "clauses": [{"edit": 1, "spec": "ADD COLUMN `qty` INT", "action": "add", "object": "column",
                          "name": "qty", "table": "orders"}]},
        ])

    def test_views_and_routines(self):
        code, result = self.p.edit([
            {"op": "add_view", "view": {"name": "view1", "definition": "SELECT 1"}},
            {"op": "add_routine", "routine": {"name": "routine1", "kind": "procedure",
                                              "body": "BEGIN\n  SELECT 1;\nEND"}},
            {"op": "drop_view", "view": "customer_orders"},
        ], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual([n["kind"] for n in result["notes"]], ["routine-created"])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        # After the last routine, restore_roles, in the script's DELIMITER
        # block and with its delimiter.
        self.assertIn("END%%\nCREATE PROCEDURE routine1()\nBEGIN\n  SELECT 1;\nEND%%\nDELIMITER ;", self.p.script)
        routines = (self.p.dev / "sections" / "150_routines.sql").read_text()
        self.assertNotIn("customer_orders", routines)
        self.assertIn("CREATE VIEW view1 AS SELECT 1;", routines)
        self.checks()

    def test_replace_a_view_and_a_routine_in_place(self):
        """msm's set_schema_statements: objects the project has are replaced
        where they stand, in their included file and DELIMITER block."""
        code, result = self.p.edit([
            {"op": "replace_view", "view": {"name": "customer_orders",
                                            "definition": "SELECT c.id, c.name FROM customer c"}},
            {"op": "replace_routine", "routine": {"name": "order_count", "kind": "function",
                                                  "parameters": [{"name": "c", "type": "INT"}],
                                                  "returns": "INT", "body": "BEGIN\n  RETURN 0;\nEND"}},
        ], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual([(m["action"], m["object"], m["name"]) for m in result["migration"]],
                         [("create", "view", "customer_orders"), ("create", "function", "order_count")])
        self.assertTrue(all(m["sql"].startswith("CREATE OR REPLACE ") for m in result["migration"]))
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        routines = (self.p.dev / "sections" / "150_routines.sql").read_text()
        self.assertIn("DELIMITER %%\nCREATE FUNCTION order_count(c INT) RETURNS INT\nBEGIN\n  RETURN 0;\nEND%%\n"
                      "DELIMITER ;\nCREATE VIEW customer_orders AS SELECT c.id, c.name FROM customer c;", routines)
        self.checks()

    def files(self):
        return {f: f.read_bytes() for f in sorted(self.p.dev.rglob("*.sql"))}

    def test_a_relationship_and_its_undo(self):
        """The diagram viewer's identifying 1:n relationship, then its undo."""
        files, script = self.files(), self.p.script
        code, result = self.p.edit([
            {"op": "add_column", "table": "orders",
             "column": {"name": "customer_id1", "type": "INT", "nullable": False}},
            {"op": "set_primary_key", "table": "orders", "columns": ["id", "customer_id1"]},
            {"op": "add_foreign_key", "table": "orders", "foreign_key": {
                "name": "fk_orders_customer1", "columns": ["customer_id1"],
                "references": {"table": "customer", "columns": ["id"]}}},
            {"op": "add_index", "table": "customer",
             "index": {"name": "ix_name", "kind": "index", "columns": ["name"]}},
        ], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual([m["sql"] for m in result["migration"]][1:3], [
            "ALTER TABLE `orders` DROP PRIMARY KEY, ADD PRIMARY KEY (`id`, `customer_id1`)",
            "ALTER TABLE `orders` ADD CONSTRAINT `fk_orders_customer1` FOREIGN KEY (`customer_id1`) "
            "REFERENCES `customer` (`id`)"])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        tables = (self.p.dev / "sections" / "140_tables.sql").read_text()
        self.assertIn("  customer_id1 INT NOT NULL,\n  PRIMARY KEY (id, customer_id1),\n", tables)
        self.checks()
        code, result = self.p.edit([
            {"op": "drop_index", "table": "customer", "name": "ix_name"},
            {"op": "drop_foreign_key", "table": "orders", "name": "fk_orders_customer1"},
            {"op": "set_primary_key", "table": "orders", "columns": ["id"]},
            {"op": "drop_column", "table": "orders", "column": "customer_id1"},
        ], "shop")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        # The column-level PRIMARY KEY came back as an element: the outline
        # is the one before, the text not quite.
        orders = [t for s in result["outline"]["schemas"] for t in s["tables"] if t["name"] == "orders"][0]
        self.assertEqual([ix["columns"] for ix in orders["indexes"] if ix["kind"] == "primary"], [["id"]])
        self.assertEqual(len(orders["foreign_keys"]), 1)
        self.assertEqual(self.p.script, script)
        self.assertEqual(self.files()[self.p.dev / "sections" / "150_routines.sql"],
                         files[self.p.dev / "sections" / "150_routines.sql"])

    def test_drop_table(self):
        code, result = self.p.edit([{"op": "drop_table", "table": "orders"}], "shop")
        self.assertEqual(code, 0, result)
        self.assertEqual(result["migration"], [{"edit": 0, "sql": "DROP TABLE `orders`",
                                                "action": "drop", "object": "table", "name": "orders"}])
        # The function and the view still select from it.
        self.assertEqual([n["kind"] for n in result["notes"]], ["still-referenced", "still-referenced"])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        self.assertNotIn("orders", table_names(result["outline"]))


MSM_SCRIPT = """\
-- MSM Section 110: Database Schema Creation
CREATE SCHEMA IF NOT EXISTS `shop`;
USE `shop`;

-- #############################################################################
-- MSM Section 140: Non-idempotent Schema Objects
-- #############################################################################

CREATE TABLE `customer` (
  `id` INT NOT NULL,
  PRIMARY KEY (`id`)
);

CREATE TABLE `orders` (
  `id` INT NOT NULL,
  `customer_id` INT NOT NULL,
  PRIMARY KEY (`id`),
  CONSTRAINT `fk_orders_customer` FOREIGN KEY (`customer_id`) REFERENCES `customer` (`id`)
);

-- #############################################################################
-- MSM Section 150: Idempotent Schema Objects
-- #############################################################################

DELIMITER %%

DROP PROCEDURE IF EXISTS `count_customers`%%
CREATE PROCEDURE `count_customers`()
BEGIN
  SELECT COUNT(*) AS `customers` FROM `customer`;
END%%

CREATE OR REPLACE VIEW `customer_ids` AS
    SELECT `id` FROM `customer`%%

DELIMITER ;

-- #############################################################################
-- MSM Section 170: Authorization
-- #############################################################################

SELECT 1;
"""

ADD_VIEW = {"op": "add_view", "view": {"name": "order_ids", "definition": "SELECT `id` FROM `orders`"}}
ADD_ROUTINE = {"op": "add_routine", "routine": {
    "name": "count_orders", "kind": "procedure", "body": "BEGIN\n  SELECT COUNT(*) FROM `orders`;\nEND"}}
# What the schema diagrams' tool palette sends.
ADD_TRIGGER = {"op": "add_trigger", "trigger": {
    "name": "orders_bi", "timing": "BEFORE", "events": "INSERT", "table": "orders", "body": "BEGIN\nEND"}}
ADD_EVENT = {"op": "add_event", "event": {"name": "purge", "schedule": "EVERY 1 DAY",
                                          "body": "DELETE FROM `orders`"}}


class Edit_msm_sections(unittest.TestCase):
    """Section 150 of an MSM script runs on every deployment: what the edits
    write there must be safe to run again.  msm gives the place and form
    (`at`, `form`); without them a new object follows its neighbour."""

    def setUp(self):
        dev = pathlib.Path(tempfile.mkdtemp(prefix="mdbls-msm-"))
        self.addCleanup(shutil.rmtree, dev, True)
        (dev / "shop_next.sql").write_text(MSM_SCRIPT)
        self.p = Edit_project(self, dev, "shop_next.sql")

    def apply(self, edits):
        code, result = self.p.edit(edits, "shop")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        return result

    def line_of(self, text, section):
        """The 0-based line of the script that starts with `text`, the first
        in MSM Section `section`."""
        start = self.p.script.index("-- MSM Section %d" % section)
        return self.p.script[:self.p.script.index("\n" + text, start) + 1].count("\n")

    def section(self, number):
        start = self.p.script.index("-- MSM Section %d" % number)
        end = self.p.script.find("-- MSM Section", start + 1)
        return self.p.script[start:end]

    def test_a_view_is_created_or_replaced(self):
        self.apply([ADD_VIEW])
        self.assertIn("CREATE OR REPLACE VIEW `order_ids` AS SELECT `id` FROM `orders`%%",
                      self.section(150))
        self.apply([{"op": "drop_view", "view": "order_ids"}])
        self.assertEqual(self.p.script, MSM_SCRIPT)

    def test_a_routine_is_dropped_before_its_create(self):
        result = self.apply([ADD_ROUTINE])
        self.assertIn("END%%\n\nDROP PROCEDURE IF EXISTS `count_orders`%%\nCREATE PROCEDURE `count_orders`()",
                      self.section(150))
        self.assertEqual([m["sql"].split("\n")[0] for m in result["migration"]],
                         ["CREATE PROCEDURE `count_orders`()"])
        self.apply([{"op": "drop_routine", "routine": "count_orders"}])
        self.assertEqual(self.p.script, MSM_SCRIPT)

    def test_a_sequence_goes_before_the_first_table(self):
        result = self.apply([{"op": "add_sequence", "sequence": {"name": "order_ids"},
                              "at": {"file": "", "line": self.line_of("CREATE TABLE `customer`", 140)}}])
        section = self.section(140)
        self.assertLess(section.index("CREATE SEQUENCE `order_ids`;"), section.index("CREATE TABLE"))
        self.assertEqual([(m["action"], m["object"], m["name"]) for m in result["migration"]],
                         [("create", "sequence", "order_ids")])
        self.assertEqual(result["notes"], [])
        result = self.apply([{"op": "rename_sequence", "sequence": "order_ids", "new_name": "order_numbers"}])
        self.assertEqual([m["sql"] for m in result["migration"]], ["RENAME TABLE `order_ids` TO `order_numbers`"])
        self.apply([{"op": "drop_sequence", "sequence": "order_numbers"}])
        self.assertEqual(self.p.script, MSM_SCRIPT)

    def test_a_trigger_and_an_event_are_dropped_before_their_create(self):
        result = self.apply([ADD_TRIGGER | {"form": "drop_first"}, ADD_EVENT | {"form": "drop_first"}])
        section = self.section(150)
        self.assertIn("DROP TRIGGER IF EXISTS `orders_bi`%%\nCREATE TRIGGER `orders_bi` BEFORE INSERT ON `orders`",
                      section)
        self.assertIn("DROP EVENT IF EXISTS `purge`%%\nCREATE EVENT `purge` ON SCHEDULE EVERY 1 DAY", section)
        self.assertEqual([(m["action"], m["object"], m["name"]) for m in result["migration"]],
                         [("create", "trigger", "orders_bi"), ("create", "event", "purge")])
        self.assertEqual([n["kind"] for n in result["notes"]], ["trigger-created", "event-created"])
        # The palette's undo.
        self.apply([{"op": "drop_event", "event": "purge"},
                    {"op": "drop_trigger", "trigger": "orders_bi", "table": "orders"}])
        self.assertEqual(self.p.script, MSM_SCRIPT)

    def test_a_first_view_goes_where_msm_puts_it(self):
        self.apply([{"op": "drop_view", "view": "customer_ids"}])
        self.apply([ADD_VIEW | {"at": {"file": "", "line": self.line_of("DELIMITER ;", 150)}, "form": "or_replace"}])
        self.assertIn("CREATE OR REPLACE VIEW `order_ids`", self.section(150))
        self.assertNotIn("order_ids", self.section(140))


@unittest.skipUnless((MRS_PROJECT / "development").is_dir(),
                     "no MariaDB REST Service MSM project (MDBLS_MRS_PROJECT)")
class Edit_mrs_project(unittest.TestCase):
    def setUp(self):
        self.p = Edit_project(self, MRS_PROJECT / "development", "mariadb_rest_service_next.sql",
                              blank=r"^SOURCE './sections/160_schema_diagrams\.sql'.*$")

    def test_rename_a_referenced_table(self):
        before = self.p.outline()
        fks = [fk for s in before["schemas"] for t in s["tables"] for fk in t["foreign_keys"]
               if fk["references"]["table"] == "url_host"]
        self.assertGreater(len(fks), 0)
        code, result = self.p.edit([
            {"op": "rename_table", "table": "url_host", "new_name": "url_hosts"},
            {"op": "rename_column", "table": "url_hosts", "column": "name", "new_name": "host_name"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.assertGreater(len(result["files"]), 4)
        self.p.apply(result)
        after = self.p.outline()
        self.assertEqual(after, result["outline"])
        self.assertEqual(len(after["notes"]), len(before["notes"]))
        self.assertEqual(
            len([fk for s in after["schemas"] for t in s["tables"] for fk in t["foreign_keys"]
                 if fk["references"]["table"] == "url_hosts"]), len(fks))
        self.assertNotIn("url_host", table_names(after))
        # The edited project still checks.
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())

    def test_rename_the_schema(self):
        old = "/*<msm:schema_prefix>*/mariadb_rest_service/*<msm:schema_postfix>*/"
        new = "/*<msm:schema_prefix>*/mrs_renamed/*<msm:schema_postfix>*/"
        code, result = self.p.edit([{"op": "rename_schema", "schema": old, "new_name": new, "comments": True}],
                                   "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.assertEqual(result["migration"], [])
        self.p.apply(result)
        after = self.p.outline()
        self.assertEqual(after, result["outline"])
        self.assertEqual([s["name"] for s in after["schemas"] if s["name"]], ["mrs_renamed"])
        # The banner, CREATE SCHEMA and USE: nothing names the old one.
        self.assertIn("-- `mrs_renamed`", self.p.script)
        self.assertNotIn("mariadb_rest_service`", self.p.script)
        self.assertNotIn("mariadb_rest_service/", self.p.script)
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())

    def test_rename_a_routine_and_its_drop(self):
        code, result = self.p.edit([{"op": "rename_routine", "routine": "dump_audit_log",
                                     "kind": "procedure", "new_name": "dump_the_audit_log"}],
                                   "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.assertEqual(result["migration"][0]["sql"], "DROP PROCEDURE `dump_audit_log`")
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        routines = (self.p.dev / "sections" / "150-20_procedures_functions.sql").read_text()
        self.assertIn("DROP PROCEDURE IF EXISTS `dump_the_audit_log`%%", routines)
        self.assertNotIn("dump_audit_log`", routines)

    def test_rename_a_trigger_and_an_event_and_back(self):
        files = {f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}
        code, result = self.p.edit([
            {"op": "rename_trigger", "trigger": "config_AFTER_INSERT_AUDIT_LOG", "new_name": "config_ai"},
            {"op": "rename_event", "event": "audit_log_dump_event", "new_name": "audit_log_dump"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.assertEqual([(m["action"], m["object"], m["name"]) for m in result["migration"]],
                         [("drop", "trigger", "config_AFTER_INSERT_AUDIT_LOG"), ("create", "trigger", "config_ai"),
                          ("rename", "event", "audit_log_dump_event")])
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        triggers = (self.p.dev / "sections" / "150-40_audit_log_triggers.sql").read_text()
        self.assertNotIn("`config_AFTER_INSERT_AUDIT_LOG`", triggers)
        events = (self.p.dev / "sections" / "150-50_events.sql").read_text()
        self.assertIn("DROP EVENT IF EXISTS `audit_log_dump`%%\nCREATE EVENT `audit_log_dump`", events)
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        code, result = self.p.edit([
            {"op": "rename_event", "event": "audit_log_dump", "new_name": "audit_log_dump_event"},
            {"op": "rename_trigger", "trigger": "config_ai", "new_name": "config_AFTER_INSERT_AUDIT_LOG"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual({f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}, files)

    def test_add_and_drop_a_trigger_and_an_event(self):
        before = self.p.outline()
        files = {f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}
        code, result = self.p.edit([
            {"op": "add_trigger", "trigger": {"name": "url_host_bi", "timing": "BEFORE", "events": "INSERT",
                                              "table": "url_host", "body": "BEGIN\nEND"}},
            {"op": "add_event", "event": {"name": "event1", "schedule": "EVERY 1 DAY",
                                          "body": "BEGIN\n  DELETE FROM `audit_log` WHERE FALSE;\nEND"}},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        after = self.p.outline()
        self.assertEqual(after, result["outline"])
        self.assertEqual(len(after["notes"]), len(before["notes"]))
        # After the last trigger and the last event, in their sections' files.
        self.assertIn("DROP TRIGGER IF EXISTS `url_host_bi`%%",
                      (self.p.dev / "sections" / "150-40_audit_log_triggers.sql").read_text())
        self.assertIn("DROP EVENT IF EXISTS `event1`%%", (self.p.dev / "sections" / "150-50_events.sql").read_text())
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        code, result = self.p.edit([
            {"op": "drop_event", "event": "event1"},
            {"op": "drop_trigger", "trigger": "url_host_bi", "table": "url_host"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), before)
        self.assertEqual({f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}, files)

    def test_keys_and_their_undo(self):
        before = self.p.outline()
        files = {f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}
        code, result = self.p.edit([
            {"op": "add_column", "table": "url_host",
             "column": {"name": "alias_id", "type": "BINARY(16)"}},
            {"op": "add_index", "table": "url_host",
             "index": {"name": "fk_url_host_alias_UNIQUE", "kind": "unique", "columns": ["alias_id"]}},
            {"op": "add_foreign_key", "table": "url_host", "foreign_key": {
                "name": "fk_url_host_alias", "columns": ["alias_id"],
                "references": {"table": "url_host_alias", "columns": ["id"]}}},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        code, result = self.p.edit([
            {"op": "drop_foreign_key", "table": "url_host", "name": "fk_url_host_alias"},
            {"op": "drop_index", "table": "url_host", "name": "fk_url_host_alias_UNIQUE"},
            {"op": "drop_column", "table": "url_host", "column": "alias_id"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), before)
        self.assertEqual({f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}, files)

    def test_placement_as_msm_sends_it(self):
        """msm places each add op (`at`, `form`) from the outline's ranges."""
        before = self.p.outline()
        files = {f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}
        script = self.p.script
        schema = next(s for s in before["schemas"] if s["name"] == "mariadb_rest_service")
        includes = before["includes"]

        def after_last(kind):
            o = schema[kind][-1]
            return {"file": includes[o["source"]]["file"], "after": o["range"]["end"]}

        def rel(name):
            return "sections/" + name

        tables = rel("140-10_tables.sql")
        # Before the second table's banner, which has a blank line above it:
        # the first one's sits on the section's title, and a statement put
        # there gets a blank line above it that its drop cannot tell is new.
        first_table, second_table = schema["tables"][0], schema["tables"][1]
        table_banner = second_table["range"]["start"]["line"] - 3  # its "-- ---" border
        views = (self.p.dev / rel("150-10_views.sql")).read_text()
        last_table = after_last("tables")
        last_table["file"] = tables  # by its path relative to --source-dir
        code, result = self.p.edit([
            {"op": "add_table", "table": {"name": "zz_table", "columns": [{"name": "id", "type": "INT"}]},
             "form": "create", "at": last_table},
            {"op": "add_sequence", "sequence": {"name": "zz_sequence"}, "form": "create",
             "at": {"file": tables, "line": table_banner}},
            {"op": "add_view", "view": {"name": "zz_view", "definition": "SELECT 1"}, "form": "or_replace",
             "at": {"file": rel("150-10_views.sql"), "line": views.count("\n")}},
            ADD_ROUTINE | {"routine": dict(ADD_ROUTINE["routine"], name="zz_routine"), "form": "drop_first",
                           "at": {"file": "-", "line": script[:script.index("-- MSM Section 170")].count("\n") - 1}},
            {"op": "add_event", "event": {"name": "zz_event", "schedule": "EVERY 1 DAY",
                                          "body": "BEGIN\n  DELETE FROM `audit_log` WHERE FALSE;\nEND"},
             "form": "or_replace", "at": after_last("events")},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), result["outline"])
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        text = (self.p.dev / tables).read_text()
        self.assertLess(text.index(f"-- Table `{first_table['name']}`"), text.index("CREATE SEQUENCE `zz_sequence`;"))
        self.assertLess(text.index("CREATE SEQUENCE `zz_sequence`;"), text.index(f"-- Table `{second_table['name']}`"))
        self.assertIn("CREATE TABLE `zz_table`", text)
        self.assertTrue((self.p.dev / rel("150-10_views.sql")).read_text().endswith(
            "\nCREATE OR REPLACE VIEW `zz_view` AS SELECT 1;\n"))
        # In the events' DELIMITER block, with its delimiter.
        self.assertIn("CREATE OR REPLACE EVENT `zz_event`",
                      (self.p.dev / rel("150-50_events.sql")).read_text().split("DELIMITER ;")[-2])
        # A block of its own: the line is outside one.
        self.assertRegex(self.p.script, r"DELIMITER (\S+)\nDROP PROCEDURE IF EXISTS `zz_routine`\1\n"
                                        r"CREATE PROCEDURE `zz_routine`\(\)")
        self.assertEqual([(m["action"], m["object"], m["name"]) for m in result["migration"]],
                         [("create", "table", "zz_table"), ("create", "sequence", "zz_sequence"),
                          ("create", "view", "zz_view"), ("create", "procedure", "zz_routine"),
                          ("create", "event", "zz_event")])
        # Dropped again: the files as they were.
        code, result = self.p.edit([
            {"op": "drop_event", "event": "zz_event"},
            {"op": "drop_routine", "routine": "zz_routine"},
            {"op": "drop_view", "view": "zz_view"},
            {"op": "drop_sequence", "sequence": "zz_sequence"},
            {"op": "drop_table", "table": "zz_table"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), before)
        self.assertEqual(self.p.script, script)
        self.assertEqual({f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}, files)

    def after_last_in(self, outline, kind, file_name):
        """`at` after the last object of `kind` in breakout file `file_name`,
        as msm sends it, and that file's path in the development folder."""
        schema = next(s for s in outline["schemas"] if s["name"] == "mariadb_rest_service")
        includes = outline["includes"]
        last = [o for o in schema[kind] if "source" in o and includes[o["source"]]["file"].endswith(file_name)][-1]
        return {"file": includes[last["source"]]["file"], "after": last["range"]["end"]}, \
            next(self.p.dev.rglob(file_name))

    def test_new_views_and_routines_where_msm_puts_them(self):
        before = self.p.outline()
        view_at, views = self.after_last_in(before, "views", "150-10_views.sql")
        routine_at, routines = self.after_last_in(before, "routines", "150-20_procedures_functions.sql")
        script = self.p.script
        code, result = self.p.edit([ADD_VIEW | {"view": {"name": "view1", "definition": "SELECT 1"},
                                                "at": view_at, "form": "or_replace"},
                                    ADD_ROUTINE | {"routine": dict(ADD_ROUTINE["routine"], name="routine1"),
                                                   "at": routine_at, "form": "drop_first"}],
                                   "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        # Each in its breakout file, the script unchanged.
        self.assertEqual(sorted(f["file"] for f in result["files"]),
                         sorted(str(f.relative_to(self.p.dev)) for f in (views, routines)))
        self.assertEqual(self.p.script, script)
        self.assertIn("CREATE OR REPLACE VIEW `view1` AS SELECT 1;", views.read_text())
        self.assertRegex(routines.read_text(),
                         r"DELIMITER (\S+)\n(?:.*\n)*?DROP PROCEDURE IF EXISTS `routine1`\1\nCREATE PROCEDURE `routine1`\(\)")
        self.assertEqual(self.p.outline(), result["outline"])

    def test_add_and_drop(self):
        before = self.p.outline()
        files = {f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}
        script = self.p.script
        code, result = self.p.edit([
            {"op": "add_table", "table": {
                "name": "audit_note",
                "columns": [{"name": "id", "type": "BINARY(16)", "nullable": False},
                            {"name": "url_host_id", "type": "BINARY(16)", "nullable": False},
                            {"name": "note", "type": "TEXT"}],
                "indexes": [{"kind": "primary", "columns": ["id"]}],
                "foreign_keys": [{"name": "fk_audit_note_url_host", "columns": ["url_host_id"],
                                  "references": {"table": "url_host", "columns": ["id"]}}]}},
            {"op": "add_column", "table": "url_host", "column": {"name": "remark", "type": "TEXT"}},
            {"op": "add_view", "view": {"name": "view1", "definition": "SELECT 1"}},
            {"op": "add_routine", "routine": {"name": "routine1", "kind": "procedure",
                                              "body": "BEGIN\nEND"}},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        after = self.p.outline()
        self.assertEqual(after, result["outline"])
        self.assertEqual(len(after["notes"]), len(before["notes"]))
        self.assertIn("audit_note", table_names(after))
        check = self.p.run("check", "--source-dir", str(self.p.dev), "-")
        self.assertEqual(check.returncode, 0, check.stdout.decode())
        # And all of it undone.
        code, result = self.p.edit([
            {"op": "drop_routine", "routine": "routine1"},
            {"op": "drop_view", "view": "view1"},
            {"op": "drop_column", "table": "url_host", "column": "remark"},
            {"op": "drop_table", "table": "audit_note"},
        ], "mariadb_rest_service")
        self.assertEqual(code, 0, result)
        self.p.apply(result)
        self.assertEqual(self.p.outline(), before)
        self.assertEqual({f: f.read_bytes() for f in self.p.dev.rglob("*.sql")}, files)
        self.assertEqual(self.p.script, script)


def outline_table(sql, name):
    """Table `name` of the outline of `sql`, as msm sends it."""
    answer = subprocess.run([BINARY, "outline", "-"], input=sql.encode(), capture_output=True, timeout=120)
    outline = json.loads(answer.stdout)
    return next(t for s in outline["schemas"] for t in s["tables"] if t["name"] == name)


def edit_script(script, edits, **request):
    """The answer of `edit` on `script` (stdin), and the script edited."""
    with tempfile.TemporaryDirectory(prefix="mdbls-edit-") as d:
        path = pathlib.Path(d) / "request.json"
        path.write_text(json.dumps({"format": 1, "schema": None, "edits": edits, **request}))
        answer = subprocess.run([BINARY, "edit", "--edits", str(path), "-"], input=script.encode(),
                                capture_output=True, timeout=120)
    result = json.loads(answer.stdout)
    if answer.returncode != 0:
        return answer.returncode, result, None
    edited = script
    for f in result["files"]:
        if f["file"] == "-":
            edited = apply_edits(script, f["edits"])
    return 0, result, edited


def migration_sql(result):
    """The migration of an edit's answer as one script."""
    return "".join(m["sql"] + ";\n" for m in result["migration"])


_server = None


def tearDownModule():
    if _server is not None:
        _server.stop()


class Server_case(unittest.TestCase):
    """Tests on the module's sandbox server, started once for all."""

    @classmethod
    def setUpClass(cls):
        global _server
        if _server is None:
            _server = sandbox.Sandbox()
        cls.server = _server

    def deploy(self, schema, script):
        self.deploy_all({schema: script})

    def deploy_all(self, scripts):
        """Each schema made anew from its script, in one call."""
        self.server.sql("".join("DROP DATABASE IF EXISTS `%s`; CREATE DATABASE `%s`; USE `%s`; %s\n"
                                % (schema, schema, schema, script) for schema, script in scripts.items()))

    def show(self, schema, table):
        """SHOW CREATE TABLE without the AUTO_INCREMENT counter, the keys
        and constraints in one order (the server's follows their history)."""
        sql = re.sub(r" AUTO_INCREMENT=\d+", "", self.server.query("SHOW CREATE TABLE `%s`.`%s`" % (schema, table)))
        lines = [line.rstrip(",") for line in sql.split("\n")]
        keys = sorted(line for line in lines if re.match(r"  (KEY|UNIQUE KEY|FULLTEXT|SPATIAL|CONSTRAINT) ", line))
        return "\n".join([line for line in lines if line not in keys] + keys)


@unittest.skipUnless(sandbox.mariadbd() and sandbox.shell_bin_dir(), "no mariadbd or no MariaDB Shell")
class Replace_table_on_a_server(Server_case):
    """replace_table as msm uses it: the agent's CREATE TABLE outlined and
    sent.  On a server, the migration run on the old script's tables (rows
    in them, foreign_key_checks=0 as MSM deploys) must give the tables the
    edited script creates, and those the agent's SQL creates."""

    def replace(self, old, new, table, rows="", renames=None, tables=None, as_new=True):
        """The answer of the replace; `tables`: those compared (`table`)."""
        edit = {"op": "replace_table", "table": outline_table(new, table)}
        if renames:
            edit["renames"] = {"columns": renames}
        code, result, edited = edit_script(old, [edit])
        self.assertEqual(code, 0, result)
        self.assertTrue(all(m["edit"] == 0 for m in result["migration"]))
        migration = migration_sql(result)
        self.deploy_all({"migrated": old + "\n" + rows + "\nSET foreign_key_checks = 0;\n" + migration,
                         "edited": edited, "sent": new})
        for t in tables or [table]:
            self.assertEqual(self.show("migrated", t), self.show("edited", t), migration)
            if as_new:
                self.assertEqual(self.show("edited", t), self.show("sent", t), edited)
        return result

    def test_a_column_added_one_moved_and_an_index_changed(self):
        customer = "CREATE TABLE customer (id INT NOT NULL AUTO_INCREMENT PRIMARY KEY, name VARCHAR(45) NOT NULL);\n"
        old = customer + (
            "CREATE TABLE orders (\n"
            "  id INT NOT NULL,\n"
            "  customer_id INT NOT NULL,\n"
            "  note TEXT, -- free text\n"
            "  PRIMARY KEY (id),\n"
            "  INDEX ix_note (note(10), customer_id),\n"
            "  CONSTRAINT fk_orders_customer FOREIGN KEY (customer_id) REFERENCES customer (id)\n"
            ") ENGINE=InnoDB COMMENT='the orders';\n")
        new = customer + (
            "CREATE TABLE orders (\n"
            "  id INT NOT NULL,\n"
            "  note TEXT,\n"
            "  customer_id INT NOT NULL,\n"
            "  total DECIMAL(10,2) NOT NULL DEFAULT 0,\n"
            "  PRIMARY KEY (id),\n"
            "  INDEX ix_note (note(20)),\n"
            "  CONSTRAINT fk_orders_customer FOREIGN KEY (customer_id) REFERENCES customer (id)\n"
            ") ENGINE=InnoDB COMMENT='the orders';\n")
        result = self.replace(old, new, "orders",
                              rows="INSERT INTO customer (name) VALUES ('a'); INSERT INTO orders VALUES (1, 1, 'x');")
        self.assertEqual([m["sql"] for m in result["migration"]], [
            "ALTER TABLE `orders` DROP INDEX `ix_note`, "
            "ADD COLUMN `total` DECIMAL(10,2) NOT NULL DEFAULT 0 AFTER `customer_id`, "
            "MODIFY COLUMN `note` TEXT AFTER `id`, ADD INDEX `ix_note` (`note`(20))"])
        self.assertEqual(result["notes"], [])
        self.assertEqual(self.server.query("SELECT note FROM migrated.orders"), "x")

    def test_columns_changed_moved_dropped_and_added(self):
        old = "CREATE TABLE t (a INT, b INT, c VARCHAR(10), d INT, KEY ix_b (b));\n"
        new = ("CREATE TABLE t (c VARCHAR(20) NOT NULL DEFAULT '', a BIGINT COMMENT 'the a', d INT, e INT DEFAULT 5,\n"
               "  UNIQUE KEY ix_d (d, a));\n")
        self.replace(old, new, "t", rows="INSERT INTO t VALUES (1, 2, 'x', 4);")
        self.assertEqual(self.server.query("SELECT CONCAT(c, a, d, e) FROM migrated.t"), "x145")

    def test_foreign_keys_and_checks(self):
        old = ("CREATE TABLE p (id INT PRIMARY KEY);\n"
               "CREATE TABLE t (\n"
               "  id INT PRIMARY KEY,\n"
               "  p_id INT,\n"
               "  n INT CHECK (n > 0),\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id),\n"
               "  CONSTRAINT c_n CHECK (n < 100),\n"
               "  CONSTRAINT c_50 CHECK (n <> 50)\n"
               ");\n")
        new = ("CREATE TABLE p (id INT PRIMARY KEY);\n"
               "CREATE TABLE t (\n"
               "  id INT PRIMARY KEY,\n"
               "  p_id INT,\n"
               "  n INT CHECK (n >= 0),\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id) ON DELETE CASCADE,\n"
               "  CONSTRAINT c_n CHECK (n < 1000),\n"
               "  CONSTRAINT c_7 CHECK (n <> 7)\n"
               ");\n")
        result = self.replace(old, new, "t", rows="INSERT INTO p VALUES (1); INSERT INTO t VALUES (1, 1, 5);")
        self.assertEqual(result["notes"], [])

    def test_an_auto_increment_key_comes_and_goes(self):
        result = self.replace("CREATE TABLE t (a INT);\n",
                              "CREATE TABLE t (id INT NOT NULL AUTO_INCREMENT PRIMARY KEY, a INT);\n",
                              "t", rows="INSERT INTO t VALUES (10), (20);")
        self.assertEqual([m["sql"] for m in result["migration"]],
                         ["ALTER TABLE `t` ADD COLUMN `id` INT NOT NULL AUTO_INCREMENT FIRST, ADD PRIMARY KEY (`id`)"])
        self.replace("CREATE TABLE t (id INT NOT NULL AUTO_INCREMENT PRIMARY KEY, a INT);\n",
                     "CREATE TABLE t (id INT NOT NULL, a INT);\n", "t", rows="INSERT INTO t (a) VALUES (10), (20);")
        self.replace("CREATE TABLE t (id INT NOT NULL, a INT);\n",
                     "CREATE TABLE t (id INT NOT NULL AUTO_INCREMENT, a INT, PRIMARY KEY (id));\n", "t",
                     rows="INSERT INTO t VALUES (1, 10), (2, 20);")

    def test_a_primary_key_changes(self):
        # A column leaving the key becomes nullable on the server too.
        self.replace("CREATE TABLE t (a INT, b INT, PRIMARY KEY (a, b));\n",
                     "CREATE TABLE t (a INT NOT NULL, b INT, PRIMARY KEY (a));\n", "t",
                     rows="INSERT INTO t VALUES (1, 2);")
        self.replace("CREATE TABLE t (a INT, b INT NOT NULL, PRIMARY KEY (a) COMMENT 'x');\n",
                     "CREATE TABLE t (a INT NOT NULL, b INT NOT NULL, PRIMARY KEY (a, b) COMMENT 'y');\n", "t",
                     rows="INSERT INTO t VALUES (1, 2);")

    def test_renames_keep_the_data(self):
        old = ("CREATE TABLE t (id INT PRIMARY KEY, nm VARCHAR(10), q INT);\n"
               "CREATE VIEW v AS SELECT nm, q FROM t;\n")
        new = ("CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(40), qty INT);\n"
               "CREATE VIEW v AS SELECT name, qty FROM t;\n")
        result = self.replace(old, new, "t", rows="INSERT INTO t VALUES (1, 'n', 2);",
                              renames={"nm": "name", "q": "qty"})
        # The rename alone, the rename with a change.
        self.assertEqual([m["sql"] for m in result["migration"]],
                         ["ALTER TABLE `t` RENAME COLUMN `q` TO `qty`, CHANGE COLUMN `nm` `name` VARCHAR(40)"])
        self.assertEqual(self.server.query("SELECT CONCAT(name, qty) FROM migrated.t"), "n2")

    def test_renamed_columns_in_expressions(self):
        # MariaDB renames a column in the table's CHECKs, generated columns,
        # defaults and PARTITION BY itself: they stay, renamed in the script.
        for old, new in [
                ("CREATE TABLE t (id INT, a INT, g INT AS (a + 1), d INT DEFAULT (a * 2)) PARTITION BY HASH (a);\n",
                 "CREATE TABLE t (id INT, b INT, g INT AS (b + 1), d INT DEFAULT (b * 2)) PARTITION BY HASH (b);\n"),
                ("CREATE TABLE t (id INT, a INT, g INT AS (a + 1) PERSISTENT);\n",
                 "CREATE TABLE t (id INT, b BIGINT, g INT AS (b + 1) PERSISTENT);\n"),
                ("CREATE TABLE t (id INT PRIMARY KEY, a INT, CHECK (a > 0));\n",
                 "CREATE TABLE t (id INT PRIMARY KEY, b INT, CHECK (b > 0));\n"),
                ("CREATE TABLE t (id INT PRIMARY KEY, a INT, CHECK (a > 0));\n",
                 "CREATE TABLE t (id INT PRIMARY KEY, b BIGINT, CHECK (b > 0));\n"),
                ("CREATE TABLE t (id INT PRIMARY KEY, a INT CHECK (a > 0), CONSTRAINT c CHECK (a < 100));\n",
                 "CREATE TABLE t (id INT PRIMARY KEY, b BIGINT CHECK (b > 0), CONSTRAINT c CHECK (b < 100));\n")]:
            with self.subTest(new=new):
                result = self.replace(old, new, "t", rows="INSERT INTO t (id, a) VALUES (1, 5);", renames={"a": "b"})
                self.assertEqual(result["notes"], [])
                self.assertTrue(all("CONSTRAINT" not in m["sql"] for m in result["migration"]), result["migration"])

    def test_an_index_a_foreign_key_needs_changes(self):
        old = ("CREATE TABLE p (id INT PRIMARY KEY);\n"
               "CREATE TABLE t (id INT PRIMARY KEY, p_id INT, KEY ix_p (p_id),\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id));\n")
        new = ("CREATE TABLE p (id INT PRIMARY KEY);\n"
               "CREATE TABLE t (id INT PRIMARY KEY, p_id INT, KEY ix_p (p_id, id),\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id));\n")
        result = self.replace(old, new, "t", rows="INSERT INTO p VALUES (1); INSERT INTO t VALUES (1, 1);")
        self.assertEqual([m["sql"] for m in result["migration"]],
                         ["ALTER TABLE `t` DROP INDEX `ix_p`, ADD INDEX `ix_p` (`p_id`, `id`)"])

    def test_a_column_another_table_references_changes(self):
        old = ("CREATE TABLE p (id INT NOT NULL PRIMARY KEY);\n"
               "CREATE TABLE t (id INT PRIMARY KEY, p_id INT,\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id));\n")
        new = ("CREATE TABLE p (id INT NOT NULL PRIMARY KEY COMMENT 'the key', label VARCHAR(10));\n"
               "CREATE TABLE t (id INT PRIMARY KEY, p_id INT,\n"
               "  CONSTRAINT fk_t_p FOREIGN KEY (p_id) REFERENCES p (id));\n")
        self.replace(old, new, "p", rows="INSERT INTO p VALUES (1); INSERT INTO t VALUES (1, 1);", tables=["p", "t"])



@unittest.skipUnless(sandbox.mariadbd() and sandbox.shell_bin_dir(), "no mariadbd or no MariaDB Shell")
class Column_moves_on_a_server(Server_case):
    """modify_column with after/first as the Table Editor sends it: the
    moves in the new order, each after the column just before it.  The
    migration, merged and not, run on the old tables (with rows) must give
    the tables the edited script creates, in the order asked for."""

    @staticmethod
    def moves(columns, order, changed=()):
        """The edits that put `columns` (name: type) in `order`."""
        now, edits = list(columns), []
        for k, c in enumerate(order):
            before = order[k - 1] if k else None
            at = now.index(c)
            if (now[at - 1] if at else None) == before and c not in changed:
                continue
            edit = {"op": "modify_column", "table": "t", "column": c,
                    "new_column": {"name": c, "type": "BIGINT" if c in changed else columns[c]}}
            if before is None:
                edit["first"] = True
            else:
                edit["after"] = before
            edits.append(edit)
            now.remove(c)
            now.insert(now.index(before) + 1 if before else 0, c)
        return edits

    def check(self, script, columns, order, changed=()):
        """The answer with merge_alters; both migrations run."""
        edits = self.moves(columns, order, changed)
        rows = "INSERT INTO t VALUES (%s);\n" % ", ".join(str(k) for k in range(len(columns)))
        results, scripts = {}, {}
        for merged in (True, False):
            code, result, edited = edit_script(script, edits, merge_alters=merged)
            self.assertEqual(code, 0, result)
            results[merged] = result
            scripts["migrated_%d" % merged] = script + rows + "SET foreign_key_checks = 0;\n" + migration_sql(result)
        scripts["edited"] = edited
        self.deploy_all(scripts)
        migrations = "\n".join(migration_sql(r) for r in results.values())
        # Each migrated table's column order and its row, in that order.
        got = self.server.query("SELECT CONCAT_WS('|', %s)" % ", ".join(
            "(SELECT GROUP_CONCAT(COLUMN_NAME ORDER BY ORDINAL_POSITION) FROM information_schema.COLUMNS "
            "WHERE TABLE_SCHEMA = '%s' AND TABLE_NAME = 't'), (SELECT CONCAT_WS(',', %s) FROM `%s`.t)"
            % (m, ", ".join(order), m) for m in ("migrated_1", "migrated_0")))
        want = ",".join(order) + "|" + ",".join(str(list(columns).index(c)) for c in order)
        self.assertEqual(got, want + "|" + want, migrations)
        shown = self.show("edited", "t")
        for m in ("migrated_1", "migrated_0"):
            self.assertEqual(self.show(m, "t"), shown, migrations)
        return results[True]

    def test_moves_in_the_create_table(self):
        columns = {c: "INT" for c in "abcdef"}
        script = ("CREATE TABLE t (\n" + "".join("  %s INT, -- %s\n" % (c, c) for c in "abcde") +
                  "  f INT -- f\n);\n")
        rng = random.Random(7)
        orders = [list("fabcde"), list("bcdefa"), list("fedcba"), list("acebdf"), list("badcfe")]
        orders += [rng.sample(list(columns), len(columns)) for _ in range(10)]
        for order in orders:
            with self.subTest(order="".join(order)):
                self.check(script, columns, order, changed=order[:1])

    def test_moves_merged_into_one_statement(self):
        columns = {c: "INT" for c in "abcd"}
        result = self.check("CREATE TABLE t (a INT, b INT, c INT, d INT);\n", columns, list("dcab"))
        self.assertEqual([m["sql"] for m in result["migration"]],
                         ["ALTER TABLE `t` MODIFY COLUMN `d` INT FIRST, MODIFY COLUMN `c` INT AFTER `d`"])

    def test_foreign_key_columns_move_with_their_keys(self):
        # A move keeps the type: no DROP FOREIGN KEY and ADD CONSTRAINT
        # around it, also with foreign_key_checks=1.
        script = ("CREATE TABLE customer (id INT NOT NULL AUTO_INCREMENT PRIMARY KEY, name VARCHAR(10));\n"
                  "CREATE TABLE orders (id INT PRIMARY KEY, note TEXT, customer_id INT NOT NULL,\n"
                  "  CONSTRAINT fk_orders_customer FOREIGN KEY (customer_id) REFERENCES customer (id));\n")
        edits = [{"op": "modify_column", "table": "orders", "column": "customer_id",
                  "new_column": {"name": "customer_id", "type": "INT", "nullable": False}, "first": True},
                 {"op": "modify_column", "table": "customer", "column": "id",
                  "new_column": {"name": "id", "type": "INT", "nullable": False, "auto_increment": True},
                  "after": "name"}]
        code, result, edited = edit_script(script, edits, merge_alters=True)
        self.assertEqual(code, 0, result)
        self.assertEqual([m["sql"] for m in result["migration"]], [
            "ALTER TABLE `orders` MODIFY COLUMN `customer_id` INT NOT NULL FIRST",
            "ALTER TABLE `customer` MODIFY COLUMN `id` INT NOT NULL AUTO_INCREMENT AFTER `name`"])
        migration = migration_sql(result)
        self.deploy_all({"migrated": script + "INSERT INTO customer VALUES (1, 'a');\n"
                         "INSERT INTO orders VALUES (1, 'x', 1);\n" + migration, "edited": edited})
        for t in ("customer", "orders"):
            self.assertEqual(self.show("migrated", t), self.show("edited", t), migration)

    def test_moves_and_adds_on_a_table_alter_tables_built(self):
        # The Table Editor's pattern: a move, then a column added after the
        # same column; and a column dropped from an ADD COLUMN list.
        script = ("CREATE TABLE `t` (`a` INT NOT NULL, `b` VARCHAR(20) DEFAULT NULL COMMENT 'bee',"
                  " PRIMARY KEY (`a`)) ENGINE=InnoDB;\n"
                  "ALTER TABLE `t` ADD COLUMN `c` DATETIME DEFAULT NULL, ADD KEY `ix_c` (`c`);\n"
                  "ALTER TABLE `t` ADD COLUMN (`d` DECIMAL(10,2) NOT NULL DEFAULT 0.00, `e` TEXT);\n")
        rows = "INSERT INTO t VALUES (1, 'b', NULL, 2.5, 'e');\n"
        for edits in ([{"op": "modify_column", "table": "t", "column": "a",
                        "new_column": {"name": "a", "type": "INT", "nullable": False}, "after": "e"},
                       {"op": "add_column", "table": "t", "column": {"name": "added", "type": "INT"}, "after": "e"}],
                      [{"op": "drop_column", "table": "t", "column": "e"},
                       {"op": "modify_column", "table": "t", "column": "d",
                        "new_column": {"name": "d", "type": "DECIMAL(10,2)", "nullable": False, "default": "0.00"},
                        "first": True}]):
            with self.subTest(edits=[e["op"] for e in edits]):
                code, result, edited = edit_script(script, edits, merge_alters=True)
                self.assertEqual(code, 0, result)
                migration = migration_sql(result)
                self.deploy_all({"migrated": script + rows + migration, "edited": edited})
                self.assertEqual(self.show("migrated", "t"), self.show("edited", "t"), migration)

    def test_moves_in_alter_table_clauses(self):
        script = ("CREATE TABLE t (a INT, b INT, c INT);\n"
                  "ALTER TABLE t ADD COLUMN d INT AFTER a;\n"
                  "ALTER TABLE t MODIFY c INT FIRST;\n"
                  "ALTER TABLE t MODIFY b INT;\n")
        columns = {"c": "INT", "a": "INT", "d": "INT", "b": "INT"}
        # In its own clause; after a column a later statement defines (a
        # MODIFY of its own after that statement: cdba); first where the
        # later MODIFY c FIRST would put `c` before it (dcab, abcd: a MODIFY
        # of its own after that statement too).
        for order in (list("cabd"), list("cbad"), list("bcad"), list("cdba"), list("dcab"), list("abcd")):
            with self.subTest(order="".join(order)):
                self.check(script, columns, order)

    def test_drops_of_a_column_later_clauses_place_after(self):
        script = ("CREATE TABLE t (a INT, b INT, c INT);\n"
                  "ALTER TABLE t ADD COLUMN e INT AFTER a, MODIFY COLUMN b INT AFTER a, ADD COLUMN f INT AFTER e;\n"
                  "ALTER TABLE t ADD COLUMN g INT FIRST;\n"
                  "ALTER TABLE t MODIFY g INT AFTER a;\n")
        rows = "INSERT INTO t (a, b, c) VALUES (1, 2, 3);\n"
        for dropped in ("a", "e"):
            with self.subTest(dropped=dropped):
                code, result, edited = edit_script(script, [{"op": "drop_column", "table": "t", "column": dropped}])
                self.assertEqual(code, 0, result)
                migration = migration_sql(result)
                self.deploy_all({"migrated": script + rows + migration, "edited": edited})
                self.assertEqual(self.show("migrated", "t"), self.show("edited", "t"), edited)

def fold(statements, schema=None, *options):
    """The exit code and answer of `edit --fold` (stdin)."""
    request = {"format": 1, "statements": [{"sql": s} for s in statements]}
    if schema:
        request["schema"] = schema
    answer = subprocess.run([BINARY, "edit", "--fold", "-", *options], input=json.dumps(request).encode(),
                            capture_output=True, timeout=120)
    return answer.returncode, json.loads(answer.stdout) if answer.stdout.strip() else answer.stderr.decode()


class Fold_cli(unittest.TestCase):
    """edit --fold as msm runs it: the request, the answer, the errors."""

    def test_the_answer(self):
        code, answer = fold(["ALTER TABLE `note` ADD COLUMN `description` longtext AFTER `updated_at`",
                             "ALTER TABLE `note` MODIFY COLUMN `description` mediumtext",
                             "UPDATE note SET title = 'x'"])
        self.assertEqual(code, 0, answer)
        self.assertEqual(answer, {"format": 1, "statements": [
            {"sql": "ALTER TABLE `note` ADD COLUMN `description` mediumtext AFTER `updated_at`", "from": [0, 1],
             "action": "add", "object": "column", "name": "description", "table": "note"},
            {"sql": "UPDATE note SET title = 'x'", "from": [2]}], "removed": []})

    def test_errors(self):
        for request in ("[]", '{"format": 2, "statements": []}', '{"format": 1, "statements": [{"sql": 1}]}'):
            answer = subprocess.run([BINARY, "edit", "--fold", "-"], input=request.encode(), capture_output=True)
            self.assertEqual(answer.returncode, 1, request)
            error = json.loads(answer.stdout)["error"]
            self.assertEqual(error["kind"], "bad-request")
            self.assertNotIn("edit", error)
        # Usage: no SQL file, no --edits, and the request must be readable.
        for args in (["edit", "--fold", "-", "x.sql"], ["edit", "--fold", "-", "--edits", "e.json"],
                     ["describe", "--fold", "-"], ["edit", "--fold", "/nonexistent/request.json"]):
            answer = subprocess.run([BINARY, *args], input=b"{}", capture_output=True)
            self.assertEqual(answer.returncode, 2, args)
            self.assertEqual(answer.stdout, b"", args)
        # The sql_mode the statements are read in.
        code, answer = fold(['ALTER TABLE "t" ADD COLUMN c int', "ALTER TABLE t MODIFY c bigint"], None,
                            "--sql-mode", "ANSI_QUOTES")
        self.assertEqual([s["sql"] for s in answer["statements"]], ["ALTER TABLE `t` ADD COLUMN c bigint"])


@unittest.skipUnless(sandbox.mariadbd() and sandbox.shell_bin_dir(), "no mariadbd or no MariaDB Shell")
class Fold_migration_on_a_server(Server_case):
    """edit --fold: the statements as written and as folded, run on tables
    with rows (foreign_key_checks=0, as MSM deploys), give the same tables
    and the same rows."""

    def rows(self, schema, table):
        out = []
        for line in self.server.sql("SELECT * FROM `%s`.`%s` ORDER BY 1" % (schema, table), "--json=raw").splitlines():
            out.extend(json.loads(line).get("rows") or [])
        return out

    def check(self, base, rows, statements, tables, schema=None):
        """The answer; the folded statements checked against the written ones."""
        code, answer = fold(statements, schema)
        self.assertEqual(code, 0, answer)
        folded = [s["sql"] for s in answer["statements"]]
        start = base + rows + "SET foreign_key_checks = 0;\n"
        self.deploy_all({"written": start + "".join(s + ";\n" for s in statements),
                         "folded": start + "".join(s + ";\n" for s in folded)})
        for t in tables:
            self.assertEqual(self.show("written", t), self.show("folded", t), folded)
            self.assertEqual(self.rows("written", t), self.rows("folded", t), folded)
        return answer

    NOTE = ("CREATE TABLE note (id INT PRIMARY KEY, title VARCHAR(40), updated_at DATETIME, body TEXT);\n")
    NOTE_ROWS = "INSERT INTO note VALUES (1, 'a', '2026-01-01 00:00:00', 'x'), (2, NULL, NULL, NULL);\n"

    def test_an_add_takes_a_later_modify(self):
        answer = self.check(self.NOTE, self.NOTE_ROWS, [
            "ALTER TABLE `note` ADD COLUMN `description` longtext AFTER `updated_at`",
            "ALTER TABLE `note` MODIFY COLUMN `description` mediumtext"], ["note"])
        self.assertEqual([s["sql"] for s in answer["statements"]],
                         ["ALTER TABLE `note` ADD COLUMN `description` mediumtext AFTER `updated_at`"])
        # A rename, a place, a default the rows get either way.
        answer = self.check(self.NOTE, self.NOTE_ROWS, [
            "ALTER TABLE note ADD COLUMN n INT NOT NULL DEFAULT 3",
            "ALTER TABLE note CHANGE n m INT NOT NULL DEFAULT 3 COMMENT 'the m' FIRST"], ["note"])
        self.assertEqual(len(answer["statements"]), 1)

    def test_an_add_another_value_would_fill_stays(self):
        for later in ("MODIFY c INT NOT NULL DEFAULT 2", "MODIFY c DECIMAL(5,1) NOT NULL DEFAULT 1.5",
                      "MODIFY c INT NULL DEFAULT 1"):
            with self.subTest(later=later):
                statements = ["ALTER TABLE note ADD COLUMN c INT NOT NULL DEFAULT 1", "ALTER TABLE note " + later]
                answer = self.check(self.NOTE, self.NOTE_ROWS, statements, ["note"])
                self.assertEqual([s["sql"] for s in answer["statements"]], statements)

    def test_modifies_and_changes_take_the_last(self):
        answer = self.check(self.NOTE, self.NOTE_ROWS, [
            "ALTER TABLE note MODIFY title VARCHAR(60)",
            "ALTER TABLE note CHANGE title name VARCHAR(80) DEFAULT ''",
            "ALTER TABLE note CHANGE name label VARCHAR(100) AFTER body"], ["note"])
        self.assertEqual([s["sql"] for s in answer["statements"]],
                         ["ALTER TABLE `note` CHANGE COLUMN title label VARCHAR(100) AFTER body"])

    def test_a_narrowing_then_a_widening_keeps_the_data(self):
        # The documented difference: as written the narrowing rounds.
        statements = ["ALTER TABLE p MODIFY price DECIMAL(10,1)", "ALTER TABLE p MODIFY price DECIMAL(10,2)"]
        code, answer = fold(statements)
        self.assertEqual([s["sql"] for s in answer["statements"]], ["ALTER TABLE `p` MODIFY COLUMN price DECIMAL(10,2)"])
        start = "CREATE TABLE p (id INT PRIMARY KEY, price DECIMAL(10,2));\nINSERT INTO p VALUES (1, 1.25);\n"
        self.deploy_all({"written": start + "".join(s + ";\n" for s in statements),
                         "folded": start + answer["statements"][0]["sql"] + ";\n"})
        self.assertEqual(self.show("written", "p"), self.show("folded", "p"))
        self.assertEqual(self.server.query("SELECT CAST(price AS CHAR) FROM written.p"), "1.30")
        self.assertEqual(self.server.query("SELECT CAST(price AS CHAR) FROM folded.p"), "1.25")

    def test_an_add_and_a_drop_fold_to_nothing(self):
        answer = self.check(self.NOTE, self.NOTE_ROWS, [
            "ALTER TABLE note ADD COLUMN tmp INT, ADD COLUMN kept INT AFTER title",
            "ALTER TABLE note ADD INDEX ix_body (body(10))",
            "ALTER TABLE note ADD CONSTRAINT ck CHECK (id > 0)",
            "ALTER TABLE note DROP COLUMN tmp",
            "ALTER TABLE note DROP INDEX ix_body",
            "ALTER TABLE note DROP CONSTRAINT ck"], ["note"])
        self.assertEqual([s["sql"] for s in answer["statements"]], ["ALTER TABLE `note` ADD COLUMN kept INT AFTER title"])
        self.assertEqual(answer["removed"], [1, 2, 4, 5])

    def test_keys_that_leave_something_behind_stay(self):
        # A foreign key leaves its index; a primary key its columns NOT NULL.
        base = "CREATE TABLE r (id INT PRIMARY KEY);\nCREATE TABLE t (a INT, b INT);\n"
        for statements in (["ALTER TABLE t ADD CONSTRAINT fk FOREIGN KEY (a) REFERENCES r (id)",
                             "ALTER TABLE t DROP FOREIGN KEY fk"],
                            ["ALTER TABLE t ADD PRIMARY KEY (b)", "ALTER TABLE t DROP PRIMARY KEY"]):
            with self.subTest(statements=statements):
                answer = self.check(base, "", statements, ["t"])
                self.assertEqual([s["sql"] for s in answer["statements"]], statements)

    def test_alter_tables_merge_past_independent_ones(self):
        base = self.NOTE + "CREATE TABLE tag (id INT PRIMARY KEY, name VARCHAR(10));\n"
        answer = self.check(base, self.NOTE_ROWS + "INSERT INTO tag VALUES (1, 't');\n", [
            "ALTER TABLE note ADD COLUMN c INT",
            "ALTER TABLE tag ADD COLUMN d INT",
            "ALTER TABLE note ADD INDEX ix_c (c)",
            "ALTER TABLE note MODIFY c BIGINT"], ["note", "tag"])
        self.assertEqual([s["from"] for s in answer["statements"]], [[0, 2], [1], [3]])

    def test_barriers(self):
        base = self.NOTE + "CREATE TABLE tag (id INT PRIMARY KEY, note_id INT);\n"
        for between in ("UPDATE note SET c = 7", "ALTER TABLE tag ADD CONSTRAINT fk FOREIGN KEY (note_id) "
                        "REFERENCES note (id)", "CREATE INDEX ic ON note (c)",
                        "ALTER TABLE note ALTER COLUMN c SET DEFAULT 5"):
            with self.subTest(between=between):
                statements = ["ALTER TABLE note ADD COLUMN c INT", between, "ALTER TABLE note MODIFY c BIGINT"]
                answer = self.check(base, self.NOTE_ROWS, statements, ["note", "tag"])
                self.assertEqual([s["sql"] for s in answer["statements"]], statements)

    def test_random_runs(self):
        """Random runs of what the table editor saves; a run that fails as
        written is not one."""
        rng = random.Random(20261220)
        types = ["INT", "BIGINT", "VARCHAR(10)", "VARCHAR(40)", "TEXT", "INT NOT NULL DEFAULT 1",
                 "VARCHAR(10) DEFAULT '7'", "INT COMMENT 'c'"]
        checked = 0
        for run in range(200):
            if checked == 25:
                break
            columns = ["a", "b"]
            indexes = []
            statements = []
            for k in range(rng.randint(2, 7)):
                op = rng.choice(["add", "add", "modify", "modify", "change", "drop", "index", "unindex", "update"])
                place = rng.choice(["", "", " FIRST", " AFTER " + rng.choice(columns)])
                if op == "add":
                    name = "c%d" % k
                    statements.append("ALTER TABLE t ADD COLUMN %s %s%s" % (name, rng.choice(types), place))
                    columns.append(name)
                elif op == "modify":
                    statements.append("ALTER TABLE t MODIFY %s %s%s" % (rng.choice(columns), rng.choice(types), place))
                elif op == "change":
                    old = rng.choice(columns)
                    new = "r%d" % k
                    statements.append("ALTER TABLE t CHANGE %s %s %s" % (old, new, rng.choice(types)))
                    columns[columns.index(old)] = new
                    indexes = [(i, new if c == old else c) for i, c in indexes]
                elif op == "drop" and len(columns) > 1:
                    name = rng.choice(columns)
                    statements.append("ALTER TABLE t DROP COLUMN " + name)
                    columns.remove(name)
                    indexes = [(i, c) for i, c in indexes if c != name]
                elif op == "index":
                    name = "i%d" % k
                    column = rng.choice(columns)
                    statements.append("ALTER TABLE t ADD INDEX %s (%s)" % (name, column))
                    indexes.append((name, column))
                elif op == "unindex" and indexes:
                    name, _ = indexes.pop(rng.randrange(len(indexes)))
                    statements.append("ALTER TABLE t DROP INDEX " + name)
                elif op == "update":
                    statements.append("UPDATE t SET %s = 7" % rng.choice(columns))
            base = "CREATE TABLE t (id INT PRIMARY KEY, a VARCHAR(10), b INT);\n"
            rows = "INSERT INTO t VALUES (1, '7', 7), (2, NULL, NULL);\n"
            try:
                self.deploy("written", base + rows + "SET foreign_key_checks = 0;\n" +
                            "".join(s + ";\n" for s in statements))
            except RuntimeError:
                continue
            with self.subTest(statements=statements):
                self.check(base, rows, statements, ["t"])
            checked += 1
        self.assertGreaterEqual(checked, 20)


if __name__ == "__main__":
    unittest.main()
