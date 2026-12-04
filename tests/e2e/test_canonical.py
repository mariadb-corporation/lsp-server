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

"""End-to-end tests of `mariadb-lsp canonical` (docs/canonical-format.md):
canonical keys, as msm_plugin's live comparison asks for them."""

import json
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(__file__))
from test_lsp import BINARY  # noqa: E402


def run_cli(*args, stdin=None):
    return subprocess.run([BINARY, *args], input=stdin, capture_output=True, text=True, timeout=60)


REQUEST = {
    "format": 1,
    "database": "shop",
    "tables": [{"name": "t", "columns": [{"name": "id"}, {"name": "a"}, {"name": "n"}]}],
    "items": [
        {"id": "w", "kind": "query", "text": "SELECT id FROM t", "columns": None},
        {"id": "s", "kind": "query", "text": "select `t`.`id` AS `id` from `t`", "columns": None},
        {"id": "x", "kind": "expression", "table": "t", "text": "INSTR(n, '@') = 0"},
        {"id": "y", "kind": "expression", "table": "t", "text": "locate('@',`n`) = 0"},
        {"id": "z", "kind": "query", "text": "SELECT nosuch FROM t"},
    ],
}


class Canonical_test(unittest.TestCase):
    def test_help_names_the_command(self):
        # msm detects the command by this line.
        r = run_cli("--help")
        self.assertTrue(any(line.startswith("  canonical ") for line in (r.stdout + r.stderr).splitlines()))

    def test_help_lists_the_kinds(self):
        # msm detects the partitioning kind by this line.
        r = run_cli("--help")
        kinds = [line.split(":", 1)[1].split() for line in r.stdout.splitlines()
                 if line.strip().startswith("canonical kinds:")]
        self.assertEqual(kinds, [["query", "expression", "partitioning"]])

    def test_partitioning(self):
        # The outline's partitioning text against the server's SHOW CREATE TABLE form.
        request = {
            "format": 1,
            "database": "shop",
            "tables": [{"name": "t", "columns": [{"name": "id", "column_type": "int(11)"}]}],
            "items": [
                {"id": "w", "kind": "partitioning", "table": "t",
                 "text": "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (10), "
                         "PARTITION p1 VALUES LESS THAN MAXVALUE)"},
                {"id": "s", "kind": "partitioning", "table": "t",
                 "text": "PARTITION BY RANGE (`id`) (PARTITION `p0` VALUES LESS THAN (10) ENGINE = InnoDB, "
                         "PARTITION `p1` VALUES LESS THAN MAXVALUE ENGINE = InnoDB)"},
                {"id": "c", "kind": "partitioning", "table": "t",
                 "text": "PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (11), "
                         "PARTITION p1 VALUES LESS THAN MAXVALUE)"},
                {"id": "u", "kind": "partitioning", "table": "t",
                 "text": "PARTITION BY SYSTEM_TIME INTERVAL 1 DAY"},
            ],
        }
        r = run_cli("canonical", "-", stdin=json.dumps(request))
        self.assertEqual(r.returncode, 0, r.stderr)
        by_id = {i["id"]: i for i in json.loads(r.stdout)["items"]}
        self.assertIsNotNone(by_id["w"]["key"])
        self.assertEqual(by_id["w"]["key"], by_id["s"]["key"])
        self.assertNotEqual(by_id["w"]["key"], by_id["c"]["key"])
        self.assertIsNone(by_id["u"]["key"])
        self.assertEqual(by_id["u"]["reason"], "unsupported")

    def check(self, out):
        self.assertEqual(out["format"], 1)
        by_id = {i["id"]: i for i in out["items"]}
        self.assertEqual([i["id"] for i in out["items"]], ["w", "s", "x", "y", "z"])
        self.assertIsNotNone(by_id["w"]["key"])
        self.assertEqual(by_id["w"]["key"], by_id["s"]["key"])
        self.assertIsNone(by_id["w"]["reason"])
        self.assertEqual(by_id["x"]["key"], by_id["y"]["key"])
        self.assertNotEqual(by_id["w"]["key"], by_id["x"]["key"])
        self.assertIsNone(by_id["z"]["key"])
        self.assertEqual(by_id["z"]["reason"], "unresolved-column")

    def test_stdin(self):
        r = run_cli("canonical", "-", stdin=json.dumps(REQUEST))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.check(json.loads(r.stdout))

    def test_request_file(self):
        with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as f:
            json.dump(REQUEST, f)
        try:
            r = run_cli("canonical", "--request", f.name)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.check(json.loads(r.stdout))
        finally:
            os.unlink(f.name)

    def test_bad_request_exits_2(self):
        r = run_cli("canonical", "-", stdin='{"format": 9, "items": []}')
        self.assertEqual(r.returncode, 2)
        self.assertIn("format", r.stderr)
        r = run_cli("canonical")
        self.assertEqual(r.returncode, 2)
        r = run_cli("canonical", "-", stdin='{"format": 1, "items": [{"id": 1, "kind": "nosuch", "text": ""}]}')
        self.assertEqual(r.returncode, 2)
        self.assertIn("partitioning", r.stderr)


if __name__ == "__main__":
    unittest.main()
